/* SPDX-License-Identifier: BSD-3-Clause */
/* wpa_supplicant backend. Only the kernel's implemented capabilities are exposed. */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "drivers/driver.h"
#include "DriverConnection.h"
#include "MlScanInfo.h"

#define BIGSURF_AUTH_QUEUE 4
struct bigsurf_bss {
    struct wpa_scan_res *result;
    struct os_reltime seen;
    int probe, mlAttempted, nontransmitted;
    uint32_t mlFlags;
    uint64_t scanGeneration;
    struct BSMlScanInfo ml;
};
struct bigsurf_driver {
    void *context;
    struct BSDriverConnection transport;
    struct BSSupplicantChannels channels;
    unsigned channelPoll;
    struct bigsurf_bss bss[BS_SUPPLICANT_MAX_SCAN_BSS];
    size_t count;
    uint64_t scanGeneration;
    int activeDiscovery;
    u8 scanNamedBssid[ETH_ALEN];
    struct BSSupplicantScanSsid scanName;
    int scanning,failed,faultPending;
    /* Terminal lease loss: the transport is closed for good. disablePending
     * schedules exactly one EVENT_INTERFACE_DISABLED after the in-flight
     * completion, so upstream stops its scan/connect retry loop and reports
     * INTERFACE_DISABLED instead of failing every request silently. The first
     * cause is kept (failureCode is the kernel's bigsurf::Error for ERROR). */
    int disablePending;
    unsigned failureReason,failureCode;
    struct BSSupplicantAuth auth[BIGSURF_AUTH_QUEUE];
    unsigned authRead,authCount;
    int authInFlight,authenticating,authAlgorithm;
    uint64_t authCookie;
    uint32_t authFrequency;
    u8 authPeer[ETH_ALEN];
    int authCompleted,associationRequested,associationSubmitted,associationTxDone,associationTxAck,associationCompleted,associated;
    int mlAuth,mlCompleted;
    uint16_t mlRefused;
    struct BSMlSetup mlSetup;
    struct BSMlAssociationInfo mlInfo;
    int mlReconfigured;
    int associationRejected; /* rejected response seen before its TX completion */
    struct BSSupplicantAssociate association;
    u8 associationRequestIEs[BS_SUPPLICANT_MAX_FRAME];
    size_t associationRequestIELength;
    int associationRequestReceived;
    struct BSSupplicantEapol eapol[BIGSURF_AUTH_QUEUE];
    unsigned eapolRead,eapolCount;
    uint64_t eapolCookie;
    struct BSSupplicantManagement management[BIGSURF_AUTH_QUEUE];
    unsigned managementRead,managementCount;
    uint64_t managementCookie;
    int localDisconnect,remoteDisconnect,disconnectScan,recoveryStage;
    struct os_reltime scanStarted; /* last accepted scan request */
    int thermalRecovery;
    /* Owner radio power: 0 on; 1 off, upstream disable pending; 2 off; 3 on,
     * enable pending; 4 on, disable then enable pending. Nonzero blocks every
     * radio operation until upstream has observed the interface transition. */
    int radioStage;
    struct os_reltime recoveryStarted;
    unsigned disconnectSource;
    u16 disconnectReason;
    u8 disconnectPeer[ETH_ALEN];
    /* #92 roaming: the BSS the last roam teardown left (the reassociation's
     * prev_bssid) and when it was left; CQM thresholds (signal_monitor). */
    u8 roamPrevious[ETH_ALEN];
    int roamPreviousValid,roamTiming,portAuthorized;
    struct os_reltime roamStarted;
    int signalThreshold,signalHysteresis,lastSignalEvent;
};
enum {
    BIGSURF_FAILURE_NONE=0,
    BIGSURF_FAILURE_PROTOCOL,   /* malformed or unexpected kernel event/epoch */
    BIGSURF_FAILURE_TRANSPORT,  /* event read failed outside an epoch change */
    BIGSURF_FAILURE_KERNEL,     /* kernel published a terminal ERROR */
    BIGSURF_FAILURE_SUBMISSION, /* request refused without an adoptable epoch */
    BIGSURF_FAILURE_RADIO,      /* radio power transition not confirmed */
    BIGSURF_FAILURE_THERMAL     /* thermal holdoff clock unusable */
};
static const char *bigsurf_failure_name(unsigned reason) {
    static const char *const names[]={"unknown","protocol","transport","kernel error","submission","radio","thermal clock"};
    return reason<sizeof(names)/sizeof(names[0])?names[reason]:names[0];
}
static void bigsurf_note_failure(struct bigsurf_driver *driver,unsigned reason,unsigned code) {
    if(driver->failureReason)return;
    driver->failureReason=reason;driver->failureCode=code;
}
static void bigsurf_poll(void *,void *);
#define BIGSURF_SCAN_TIMEOUT_SECONDS 20
static int bigsurf_epoch_transition(struct bigsurf_driver *,uint64_t);
static int bigsurf_submission_failed_at(struct bigsurf_driver *driver,const char *function,int line) {
    if(driver->recoveryStage)return -1;
    if(!bigsurf_epoch_transition(driver,driver->transport.status.generation)) {
        bigsurf_note_failure(driver,BIGSURF_FAILURE_SUBMISSION,0);
        /* Preserve the original caller before the deferred fault poll. Only
         * terminal refusal is an error; a handled epoch remains quiet. */
        if(driver->context)
            wpa_msg(driver->context,MSG_ERROR,"BIGSURF-SUBMISSION-REFUSED %s:%d recovery=%d",function,line,driver->recoveryStage);
        driver->failed=driver->faultPending=1;BSDriverClose(&driver->transport);
    }
    return -1;
}
#define bigsurf_submission_failed(driver) bigsurf_submission_failed_at((driver),__func__,__LINE__)
static int bigsurf_radio_fault(struct bigsurf_driver *driver) {
    bigsurf_note_failure(driver,BIGSURF_FAILURE_RADIO,0);
    driver->failed=driver->faultPending=1;BSDriverClose(&driver->transport);return -1;
}
static void bigsurf_clear(struct bigsurf_driver *driver) {
    for(size_t i=0;i<driver->count;++i)os_free(driver->bss[i].result);
    os_memset(driver->bss,0,sizeof(driver->bss));driver->count=0;
}
/* cfg80211 holds the associated BSS across scans. Preserve its observation
 * time so wpa_bss_update_scan_res can distinguish it from a fresh sighting. */
static void bigsurf_clear_scan(struct bigsurf_driver *driver) {
    struct bigsurf_bss kept;os_memset(&kept,0,sizeof(kept));
    if(driver->associated)
        for(size_t i=0;i<driver->count;++i)
            if(driver->bss[i].result->freq==(int)driver->authFrequency &&
               !os_memcmp(driver->bss[i].result->bssid,driver->authPeer,ETH_ALEN)){kept=driver->bss[i];driver->bss[i].result=NULL;break;}
    bigsurf_clear(driver);
    if(kept.result){driver->bss[0]=kept;driver->count=1;}
}
static void bigsurf_complete(struct bigsurf_driver *driver,int aborted) {
    union wpa_event_data data;os_memset(&data,0,sizeof(data));
    data.scan_info.aborted=aborted;driver->scanning=0;
    // Caller must not access driver after the callback: it may cause deinit.
    wpa_supplicant_event(driver->context,EVENT_SCAN_RESULTS,&data);
}
/* Terminal: the lease is closed and never reopened by this backend (only a
 * fresh supplicant bind gets a new kernel recovery budget). The in-flight
 * operation is completed first; the following poll reports the interface
 * disabled once and polling then stops. */
static void bigsurf_fault_at(struct bigsurf_driver *driver,int line) {
    /* Diagnostic: which check declared the fault. */
    if(driver && driver->context && !driver->disablePending)wpa_msg(driver->context,MSG_ERROR,"BIGSURF-FAULT line=%d reason=%u",line,driver->failureReason);

    bigsurf_note_failure(driver,BIGSURF_FAILURE_PROTOCOL,0);
    driver->failed=1;driver->faultPending=0;driver->disablePending=1;BSDriverClose(&driver->transport);
    wpa_printf(MSG_ERROR,"bigsurf: driver lease lost: cause=%s code=%u; interface disabled until a fresh supplicant binds",
               bigsurf_failure_name(driver->failureReason),driver->failureCode);
    eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
    if(driver->scanning){bigsurf_complete(driver,1);return;}
    if(driver->associated) {
        union wpa_event_data data;os_memset(&data,0,sizeof(data));
        data.disassoc_info.reason_code=1;data.disassoc_info.locally_generated=1;
        driver->associated=0;wpa_supplicant_event(driver->context,EVENT_DISASSOC,&data);return;
    }
    if(driver->associationRequested) {
        if(driver->associationCompleted)return;
        union wpa_event_data data;os_memset(&data,0,sizeof(data));u8 peer[ETH_ALEN];
        os_memcpy(peer,driver->authPeer,ETH_ALEN);data.assoc_reject.bssid=peer;
        data.assoc_reject.timed_out=1;data.assoc_reject.timeout_reason="driver transport lost";
        wpa_supplicant_event(driver->context,EVENT_ASSOC_REJECT,&data);return;
    }
    if(driver->authenticating) {
        union wpa_event_data data;os_memset(&data,0,sizeof(data));
        os_memcpy(data.timeout_event.addr,driver->authPeer,ETH_ALEN);
        driver->authenticating=0;
        wpa_supplicant_event(driver->context,EVENT_AUTH_TIMED_OUT,&data);
    }
}
#define bigsurf_fault(driver) bigsurf_fault_at((driver),__LINE__)
static void bigsurf_reset_exchange(struct bigsurf_driver *);
static void bigsurf_signal_tick(void *,void *);
/* SME authentication can replace an associated station. Delay teardown
 * until the new request has passed the backend's frame validation. */
static int bigsurf_replacing_peer(const struct bigsurf_driver *driver,const struct wpa_driver_auth_params *params) {
    return params && params->bssid && driver->associated && driver->associationCompleted &&
        (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ROAM) && os_memcmp(params->bssid,driver->authPeer,ETH_ALEN);
}
/* Both SELECT_NETWORK and SME-initiated replacement consume the kernel's
 * new-epoch acknowledgement before another authentication can be submitted. */
static int bigsurf_leave(struct bigsurf_driver *driver,const u8 *peer,u16 reason,const struct wpa_driver_auth_params *target) {
    struct BSSupplicantDeauthenticate request;os_memset(&request,0,sizeof(request));
    request.lease.version=BS_SUPPLICANT_ABI_VERSION;request.lease.size=sizeof(request.lease);
    request.lease.generation=driver->transport.status.generation;request.reason=reason;
    request.flags=target?BS_SUPPLICANT_DEAUTH_ROAM:0;os_memcpy(request.peer,peer,ETH_ALEN);
    struct BSSupplicantEvent event;
    IOReturn status;
    if(target && (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_BSS_SELECTION)) {
        struct BSSupplicantRoam roam;os_memset(&roam,0,sizeof(roam));roam.leave=request;
        roam.frequency=target->freq;roam.ssidLength=target->ssid_len;
        os_memcpy(roam.ssid,target->ssid,target->ssid_len);os_memcpy(roam.bssid,target->bssid,ETH_ALEN);
        status=BSDriverRoam(&driver->transport,&roam);
        if(status==kIOReturnNotFound)return -1;
    } else status=BSDriverDeauthenticate(&driver->transport,&request);
    if(status!=kIOReturnSuccess ||
       BSDriverReadEvent(&driver->transport,&event)!=kIOReturnSuccess || event.kind!=BS_SUPPLICANT_EVENT_STATE ||
       event.length || event.flags)return bigsurf_submission_failed(driver);
    bigsurf_reset_exchange(driver);
    if(target) {
        os_memcpy(driver->roamPrevious,request.peer,ETH_ALEN);driver->roamPreviousValid=1;
        driver->roamTiming=!os_get_reltime(&driver->roamStarted);
        wpa_msg(driver->context,MSG_INFO,"BIGSURF-ROAM-START from=" MACSTR,MAC2STR(request.peer));
    }
    return 0;
}
static int bigsurf_send_auth(struct bigsurf_driver *driver) {
    if(!driver->authCount) {
        if(driver->associationRequested && !driver->associationSubmitted) {
            IOReturn result=driver->mlAuth?
                BSDriverMlAssociate(&driver->transport,&driver->association,&driver->mlSetup,&driver->mlRefused):
                BSDriverAssociate(&driver->transport,&driver->association);
            if(driver->mlAuth && result==kIOReturnNotFound)return -2;
            if(result!=kIOReturnSuccess)return -1;
            driver->associationSubmitted=1;
        }
        return 0;
    }
    if(driver->authInFlight)return 0;
    const struct BSSupplicantAuth *auth=&driver->auth[driver->authRead];
    IOReturn result=driver->mlAuth?BSDriverMlAuth(&driver->transport,auth,&driver->mlSetup.ap):
        BSDriverAuthenticate(&driver->transport,auth);
    // The kernel returns NotFound before staging the first frame. The SME
    // may scan again with this lease after expiry or a failed BSS IE copy.
    if(result==kIOReturnNotFound)return -2;
    if(result!=kIOReturnSuccess)return -1;
    driver->authInFlight=1;return 0;
}
// mac80211 ieee80211_send_auth appends the local Basic MLE only when
// absent. SAE's opaque scalar/element or confirm precedes the extra IEs.
static int bigsurf_auth_mle(const u8 *ies,size_t length,const u8 *address) {
    int found=0;
    while(length) {
        if(length<2 || ies[1]>length-2)return -1;
        const size_t n=2U+ies[1];
        if(ies[0]==255 && ies[1] && ies[2]==107) {
            if(found || n<12 || (WPA_GET_LE16(ies+3)&7) || ies[5]<7 ||
               5U+ies[5]>n || os_memcmp(ies+6,address,6))return -1;
            found=1;
        }
        ies+=n;length-=n;
    }
    return found;
}
static int bigsurf_authenticate(void *private,struct wpa_driver_auth_params *params) {
    struct bigsurf_driver *driver=private;
    const int replacing=bigsurf_replacing_peer(driver,params);
    if(driver->failed || driver->recoveryStage || driver->radioStage || driver->remoteDisconnect || driver->scanning || driver->disconnectScan || (driver->associationRequested && !replacing) || !params || driver->authCount==BIGSURF_AUTH_QUEUE ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_AUTH_FRAMES) ||
       !params->bssid || (params->bssid[0]&1) || !params->ssid || !params->ssid_len || params->ssid_len>32 ||
       params->freq<2412 || (params->freq>5905 && !(params->freq>=5955 && params->freq<=7115 && (params->freq-5950)%20==5)) || params->p2p || params->local_state_change ||
       driver->authCookie==UINT64_MAX)return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=params->bssid[i];if(!any)return -1;
    for(unsigned i=0;i<4;++i)if(params->wep_key_len[i])return -1;
    const int algorithm=params->auth_alg==WPA_AUTH_ALG_OPEN?0:params->auth_alg==WPA_AUTH_ALG_SAE?3:
        params->auth_alg==WPA_AUTH_ALG_FT && (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_FAST_TRANSITION)?2:-1;
    // FT (over the air) carries upstream's MDE/FTE/RSNE as elements only.
    if(algorithm<0 || ((algorithm==0 || algorithm==2) && params->auth_data_len) ||
       (algorithm==3 && (!params->auth_data || params->auth_data_len<4)) ||
       params->auth_data_len>BS_SUPPLICANT_MAX_TX_FRAME-30 ||
       params->ie_len>BS_SUPPLICANT_MAX_TX_FRAME-30-params->auth_data_len || (params->ie_len && !params->ie))return -1;
    int appendMl=0;
    if(params->mld) {
        if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_ASSOC) || !params->ap_mld_addr ||
           params->mld_link_id>=BS_ML_LINKS)return -1;
        size_t i;
        for(i=0;i<driver->count;++i) {
            const struct bigsurf_bss *b=&driver->bss[i];
            if(b->mlFlags && b->ml.linkId==params->mld_link_id && b->result->freq==params->freq &&
               !os_memcmp(b->ml.address,params->ap_mld_addr,6) && !os_memcmp(b->result->bssid,params->bssid,6))break;
        }
        if(i==driver->count)return -1;
        const int present=bigsurf_auth_mle(params->ie,params->ie_len,driver->transport.identity.address);
        if(present<0)return -1;
        appendMl=!present;
        if(appendMl && params->auth_data_len+params->ie_len>BS_SUPPLICANT_MAX_TX_FRAME-42)return -1;
    }
    if(!replacing && driver->authenticating && (driver->mlAuth!=params->mld ||
       (params->mld && (driver->mlSetup.ap.id!=params->mld_link_id ||
        os_memcmp(driver->mlSetup.ap.address,params->ap_mld_addr,6)))))return -1;
    if(algorithm==3 && WPA_GET_LE16(params->auth_data)!=1 && WPA_GET_LE16(params->auth_data)!=2)return -1;
    if(!replacing && driver->authenticating && (driver->authFrequency!=(uint32_t)params->freq ||
       os_memcmp(driver->authPeer,params->bssid,ETH_ALEN)))return -1;
    if(replacing) {
        // hostap explicitly leaves on SELECT_NETWORK and on a profile change
        // in wpas_select_network_from_last_scan. Only an intra-ESS roam can
        // arrive here with the previous association still up.
        if(params->ssid_len!=driver->association.ssidLength ||
           os_memcmp(params->ssid,driver->association.ssid,params->ssid_len))return -1;
        if(bigsurf_leave(driver,driver->authPeer,WLAN_REASON_UNSPECIFIED,params)<0)return -1;
    }
    // A successful local disconnect already completed synchronously. A newer
    // authentication cancels its deferred notification, never the other way round.
    driver->localDisconnect=driver->disconnectScan=0;
    struct BSSupplicantAuth *auth=&driver->auth[(driver->authRead+driver->authCount)%BIGSURF_AUTH_QUEUE];
    os_memset(auth,0,sizeof(*auth));
    auth->lease.version=BS_SUPPLICANT_ABI_VERSION;auth->lease.size=sizeof(auth->lease);
    auth->lease.generation=driver->transport.status.generation;
    auth->cookie=++driver->authCookie;auth->frequency=params->freq;auth->ssidLength=params->ssid_len;
    os_memcpy(auth->bssid,params->bssid,ETH_ALEN);os_memcpy(auth->ssid,params->ssid,params->ssid_len);
    auth->frame[0]=0xb0;os_memcpy(auth->frame+4,params->bssid,ETH_ALEN);
    os_memcpy(auth->frame+10,driver->transport.identity.address,ETH_ALEN);
    os_memcpy(auth->frame+16,params->bssid,ETH_ALEN);WPA_PUT_LE16(auth->frame+24,algorithm);
    size_t length=30;
    if(algorithm==0 || algorithm==2)WPA_PUT_LE16(auth->frame+26,1);
    else {os_memcpy(auth->frame+26,params->auth_data,params->auth_data_len);length=26+params->auth_data_len;}
    if(params->ie_len)os_memcpy(auth->frame+length,params->ie,params->ie_len);
    auth->length=length+params->ie_len;
    driver->mlAuth=params->mld;driver->mlCompleted=driver->mlReconfigured=0;
    if(params->mld) {
        driver->mlSetup.ap.id=params->mld_link_id;
        os_memcpy(driver->mlSetup.ap.address,params->ap_mld_addr,6);
        if(appendMl) {
            const u8 common[]={255,10,107,0,0,7};
            u8 *mle=auth->frame+auth->length;
            os_memcpy(mle,common,sizeof(common));os_memcpy(mle+6,driver->transport.identity.address,6);
            auth->length+=12;
        }
    }
    ++driver->authCount;driver->authenticating=1;driver->authAlgorithm=algorithm;driver->authCompleted=0;
    driver->authFrequency=params->freq;os_memcpy(driver->authPeer,params->bssid,ETH_ALEN);
    const int sent=bigsurf_send_auth(driver);
    if(sent==-2){bigsurf_reset_exchange(driver);return -1;}
    if(sent<0)return bigsurf_submission_failed(driver);
    return 0;
}
/* A rejected association ends that attempt but keeps the authentication, so the
 * SME may send a new request (e.g. after status 30 with a comeback time). */
static void bigsurf_end_association_attempt(struct bigsurf_driver *driver) {
    driver->associationRequested=driver->associationSubmitted=driver->associationTxDone=driver->associationTxAck=0;
    driver->associationCompleted=driver->associated=driver->associationRequestReceived=driver->associationRejected=0;
    driver->associationRequestIELength=0;
}
static int bigsurf_associate(void *private,struct wpa_driver_associate_params *params) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || driver->scanning || !driver->authCompleted || driver->associationRequested || !params ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ASSOCIATION) || !params->bssid ||
       os_memcmp(params->bssid,driver->authPeer,ETH_ALEN) || !params->ssid || !params->ssid_len || params->ssid_len>32 ||
       (params->freq.freq && params->freq.freq!=(int)driver->authFrequency) || params->mode || params->p2p ||
       (!!params->mld_params.mld_addr!=driver->mlAuth) || (!!params->mld_params.valid_links!=driver->mlAuth) ||
       params->mgmt_frame_protection<NO_MGMT_FRAME_PROTECTION || params->mgmt_frame_protection>MGMT_FRAME_PROTECTION_REQUIRED ||
       params->freq.ht_enabled || params->freq.vht_enabled || params->freq.he_enabled || params->freq.sec_channel_offset ||
       (params->freq.bandwidth && params->freq.bandwidth!=20) || params->spp_amsdu ||
       params->wpa_ie_len>BS_SUPPLICANT_MAX_ASSOC_IES || (params->wpa_ie_len && !params->wpa_ie) || driver->authCookie==UINT64_MAX)return -1;
    for(unsigned i=0;i<4;++i)if(params->wep_key_len[i])return -1;
    unsigned security;
    const int ft=params->key_mgmt_suite==WPA_KEY_MGMT_FT_PSK || params->key_mgmt_suite==WPA_KEY_MGMT_FT_IEEE8021X ||
        params->key_mgmt_suite==WPA_KEY_MGMT_FT_SAE;
    if(ft && !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_FAST_TRANSITION))return -1;
    if(params->wpa_proto==WPA_PROTO_RSN && params->pairwise_suite==WPA_CIPHER_CCMP && params->group_suite==WPA_CIPHER_CCMP &&
       (params->key_mgmt_suite==WPA_KEY_MGMT_PSK || params->key_mgmt_suite==WPA_KEY_MGMT_IEEE8021X ||
        params->key_mgmt_suite==WPA_KEY_MGMT_PSK_SHA256 || params->key_mgmt_suite==WPA_KEY_MGMT_SAE ||
        params->key_mgmt_suite==WPA_KEY_MGMT_IEEE8021X_SHA256 || ft))
        security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
    else if(!params->wpa_proto && (!params->pairwise_suite || params->pairwise_suite==WPA_CIPHER_NONE) &&
            (!params->group_suite || params->group_suite==WPA_CIPHER_NONE) &&
            (!params->key_mgmt_suite || params->key_mgmt_suite==WPA_KEY_MGMT_NONE))security=BS_SUPPLICANT_SECURITY_OPEN;
    else return -1;
    if(params->mgmt_frame_protection!=NO_MGMT_FRAME_PROTECTION) {
        if(security!=BS_SUPPLICANT_SECURITY_RSN_CCMP)return -1;
        /* Upstream SME promotes OPTIONAL to REQUIRED only when the selected
         * AP advertises MFPC/MFPR. OPTIONAL alone is not negotiated PMF. */
        if(params->mgmt_frame_protection==MGMT_FRAME_PROTECTION_REQUIRED) {
            if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF))return -1;
            security=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
        }
    }
    // SAE, including an upstream-owned cached PMKSA selected after Open System
    // auth, always requires negotiated PMF. The kernel never receives a PMK.
    if((params->key_mgmt_suite==WPA_KEY_MGMT_SAE || params->key_mgmt_suite==WPA_KEY_MGMT_FT_SAE) &&
       security!=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF)return -1;
    // WPA2-PSK-SHA256 (AKM 6) is how WPA2 networks with required PMF are
    // offered; an AP selecting it advertises MFPC, so upstream negotiates PMF.
    if(params->key_mgmt_suite==WPA_KEY_MGMT_PSK_SHA256 && security!=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF)return -1;
    // 802.1X: upstream runs EAP over the EAPOL path and derives the PMK and
    // the 4-way handshake in userspace, as for PSK (no 4WAY_HANDSHAKE_8021X
    // offload). AKM 5 is offered by APs with PMF, like AKM 6.
    if(params->key_mgmt_suite==WPA_KEY_MGMT_IEEE8021X_SHA256 && security!=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF)return -1;
    for(size_t pos=0;pos<params->wpa_ie_len;) {
        if(params->wpa_ie_len-pos<2 || params->wpa_ie[pos+1]>params->wpa_ie_len-pos-2)return -1;
        pos+=2+params->wpa_ie[pos+1];
    }
    if(driver->mlAuth) {
        const struct wpa_driver_mld_params *ml=&params->mld_params;
        struct BSMlSetup *setup=&driver->mlSetup;
        if(ml->assoc_link_id!=setup->ap.id || os_memcmp(ml->mld_addr,setup->ap.address,6) ||
           !(ml->valid_links&BIT(ml->assoc_link_id)) || (ml->valid_links&0x8000))return -1;
        setup->requested=ml->valid_links;setup->ieLength=0;
        os_memset(setup->links,0,sizeof(setup->links));
        for(unsigned id=0;id<BS_ML_LINKS;++id) {
            if(!(ml->valid_links&BIT(id)))continue;
            const size_t n=ml->mld_links[id].ies_len;
            if(!ml->mld_links[id].bssid || (ml->mld_links[id].bssid[0]&1) ||
               ml->mld_links[id].freq<=0 || n>sizeof(setup->ies)-setup->ieLength ||
               (n && (!ml->mld_links[id].ies || id==ml->assoc_link_id))) {
                params->mld_params.mld_links[id].error=-EINVAL;return -1;
            }
            struct BSMlCandidate *c=&setup->links[id];
            c->frequency=ml->mld_links[id].freq;c->disabled=ml->mld_links[id].disabled;
            os_memcpy(c->bssid,ml->mld_links[id].bssid,6);
            c->length=n;c->offset=setup->ieLength;
            if(n)os_memcpy(setup->ies+c->offset,ml->mld_links[id].ies,n);
            setup->ieLength+=n;
        }
    }
    struct BSSupplicantAssociate *request=&driver->association;os_memset(request,0,sizeof(*request));
    request->lease.version=BS_SUPPLICANT_ABI_VERSION;request->lease.size=sizeof(request->lease);
    request->lease.generation=driver->transport.status.generation;request->cookie=++driver->authCookie;
    request->frequency=driver->authFrequency;request->security=security;request->listenInterval=10;
    request->ssidLength=params->ssid_len;os_memcpy(request->ssid,params->ssid,params->ssid_len);
    // sme_associate names prev_bssid after any association of this ESS; a
    // Reassociation Request goes out only for the BSS the roam teardown left.
    if(params->prev_bssid && driver->roamPreviousValid && !os_memcmp(params->prev_bssid,driver->roamPrevious,ETH_ALEN))
        request->flags=BS_SUPPLICANT_ASSOC_REASSOCIATE;
    os_memcpy(request->bssid,params->bssid,ETH_ALEN);request->ieLength=params->wpa_ie_len;
    if(params->wpa_ie_len)os_memcpy(request->ies,params->wpa_ie,params->wpa_ie_len);
    driver->associationRequested=1;
    // The final auth response may precede its TX completion. Defer association
    // until all earlier management cookies are reclaimed, without returning Busy.
    const int sent=bigsurf_send_auth(driver);
    if(sent==-2) {
        for(unsigned id=0;id<BS_ML_LINKS;++id)
            if(driver->mlRefused&BIT(id))params->mld_params.mld_links[id].error=-ENOENT;
        bigsurf_end_association_attempt(driver);return -1;
    }
    if(sent<0)return bigsurf_submission_failed(driver);
    return 0;
}
static int bigsurf_eapol(void *private,const u8 *destination,u16 proto,const u8 *buffer,size_t length,int no_encrypt,int link_id) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || !driver->associated || !destination || !buffer || proto!=0x888e || (link_id!=-1 && (!driver->mlAuth || link_id<0 || link_id>=BS_ML_LINKS || !(driver->mlInfo.accepted&BIT(link_id)))) ||
       (no_encrypt!=0 && no_encrypt!=1) || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_EAPOL) ||
       driver->eapolCount==BIGSURF_AUTH_QUEUE || driver->eapolCookie==UINT64_MAX ||
       length<4 || length>BS_SUPPLICANT_MAX_EAPOL || 4U+WPA_GET_BE16(buffer+2)!=length)return -1;
    const u8 pae[]={1,0x80,0xc2,0,0,3};unsigned any=0;
    for(unsigned i=0;i<6;++i)any|=destination[i];
    if(!any || ((destination[0]&1) && os_memcmp(destination,pae,6)))return -1;
    struct BSSupplicantEapol *request=&driver->eapol[(driver->eapolRead+driver->eapolCount)%BIGSURF_AUTH_QUEUE];
    os_memset(request,0,sizeof(*request));request->lease.version=BS_SUPPLICANT_ABI_VERSION;
    request->lease.size=sizeof(request->lease);request->lease.generation=driver->transport.status.generation;
    request->cookie=++driver->eapolCookie;request->length=length;request->noEncrypt=no_encrypt;
    os_memcpy(request->destination,destination,6);os_memcpy(request->data,buffer,length);
    // This IPC returns only after firmware completion, so subsequent set_key
    // cannot overtake M4. Retain a copy solely for deferred TX-status callbacks.
    if(BSDriverEapol(&driver->transport,request)!=kIOReturnSuccess) {
        os_memset(request,0,sizeof(*request));return bigsurf_submission_failed(driver);
    }
    ++driver->eapolCount;return 0;
}
static void bigsurf_erase(void *memory,size_t length) {
    volatile u8 *bytes=memory;while(length--)*bytes++=0;
}
static int bigsurf_action(void *private,unsigned int frequency,unsigned int wait,const u8 *destination,
                         const u8 *source,const u8 *bssid,const u8 *body,size_t length,int no_cck,int link_id) {
    struct bigsurf_driver *driver=private;
    // On-channel actions to the associated AP: SA Query (PMF), Radio
    // Measurement (5, 802.11k neighbour/beacon reports) and WNM (10, 802.11v
    // BSS transition management). The firmware owns encryption/PN (CCMP once
    // PMF is negotiated); userspace supplies only the plain action.
    (void)wait; // No off-channel TX capability; upstream defines wait as ignored.
    const int pmf=driver->association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
    const unsigned category=body && length?body[0]:255;
    const u8 *peer=driver->authPeer,*own=driver->transport.identity.address;
    unsigned channel=driver->authFrequency;
    if(driver->mlAuth && driver->associated){
        const struct BSMlLinkInfo *selected=NULL;
        for(unsigned id=0;id<BS_ML_LINKS;++id){
            const struct BSMlLinkInfo *link=&driver->mlInfo.links[id];
            if(!(driver->mlInfo.accepted&BIT(id)) || link->frequency!=frequency)continue;
            if(link_id>=0 ? id==(unsigned)link_id :
               ((bssid && !os_memcmp(bssid,link->bssid,6)) || id==driver->mlInfo.ap.id)){
                selected=link;break;
            }
        }
        if(!selected || link_id < -1)return -1;
        peer=selected->bssid;own=selected->local;channel=selected->frequency;
        if(destination && !os_memcmp(destination,driver->mlSetup.ap.address,6))destination=peer;
        if(bssid && !os_memcmp(bssid,driver->mlSetup.ap.address,6))bssid=peer;
        if(source && !os_memcmp(source,driver->transport.identity.address,6))source=own;
    } else if(link_id!=-1)return -1;
    if(driver->failed || !driver->associated || frequency!=channel ||
       !destination || !source || !bssid || !body ||
       (category==8 ? (!pmf || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF) || length!=4 || body[1]>1) :
        (category!=5 && category!=10) || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ACTION_FRAMES) ||
        length<2 || length>BS_SUPPLICANT_MAX_TX_FRAME-24 || (pmf && !driver->portAuthorized)) ||
       (no_cck!=0 && no_cck!=1) || os_memcmp(destination,peer,6) || os_memcmp(bssid,peer,6) ||
       os_memcmp(source,own,6) || driver->managementCount==BIGSURF_AUTH_QUEUE ||
       driver->managementCookie==UINT64_MAX)return -1;
    struct BSSupplicantManagement *request=&driver->management[(driver->managementRead+driver->managementCount)%BIGSURF_AUTH_QUEUE];
    os_memset(request,0,sizeof(*request));request->lease.version=BS_SUPPLICANT_ABI_VERSION;
    request->lease.size=sizeof(request->lease);request->lease.generation=driver->transport.status.generation;
    request->cookie=++driver->managementCookie;request->frequency=frequency;request->length=(uint32_t)(24+length);
    request->frame[0]=0xd0;os_memcpy(request->frame+4,destination,6);os_memcpy(request->frame+10,source,6);
    os_memcpy(request->frame+16,bssid,6);os_memcpy(request->frame+24,body,length);
    if(BSDriverManagement(&driver->transport,request)!=kIOReturnSuccess) {
        os_memset(request,0,sizeof(*request));return bigsurf_submission_failed(driver);
    }
    ++driver->managementCount;return 0;
}
/* Diagnostic: name the refusing check of a key request in the control-interface
 * event stream (no key material). */
static int bigsurf_key_refused(struct bigsurf_driver *driver,const struct wpa_driver_set_key_params *params,int line,IOReturn result) {
    if(driver && driver->context)
        wpa_msg(driver->context,MSG_INFO,"BIGSURF-KEY-REFUSED line=%d idx=%d alg=%d flag=0x%x tx=%d seq=%zu associated=%d ret=0x%x "
                "failed=%d reason=%d caps=0x%llx link=%d vlan=%d ifname=%d own=%d",
                line,params?params->key_idx:-1,params?(int)params->alg:-1,params?(unsigned)params->key_flag:0,
                params?params->set_tx:-1,params?params->seq_len:0,driver->associated,(unsigned)result,
                driver->failed,(int)driver->failureReason,(unsigned long long)driver->transport.status.capabilities,
                params?params->link_id:-9,params?params->vlan_id:-9,
                params && params->ifname?!os_strcmp(params->ifname,driver->transport.identity.interfaceName):-1,
                params && params->own_addr?!os_memcmp(params->own_addr,driver->transport.identity.address,ETH_ALEN):-1);
    return -1;
}
static int bigsurf_key(void *private,struct wpa_driver_set_key_params *params) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || !params || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_CCMP_KEYS) ||
       (params->ifname && os_strcmp(params->ifname,driver->transport.identity.interfaceName)) ||
       (params->own_addr && os_memcmp(params->own_addr,driver->transport.identity.address,ETH_ALEN)) ||
       params->vlan_id || params->ltf_keyseed_len || params->ltf_keyseed ||
       params->key_idx<0 || params->key_idx>7 || (params->set_tx!=0 && params->set_tx!=1))return bigsurf_key_refused(driver,params,__LINE__,0);
    const int install=params->alg!=WPA_ALG_NONE;
    const int group=params->key_flag==(install?KEY_FLAG_GROUP_RX:KEY_FLAG_GROUP);
    const int pmf=(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF) &&
        driver->association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
    const int ml=driver->mlAuth && driver->associated;
    const int mlKeys=ml && (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_KEYS);
    const int integrity=params->key_idx>=4;
    // Hostap scopes PTKs to the AP MLD and group keys to accepted IEEE links.
    // A pre-association clear can name an empty slot on a different BSS.
    if(driver->mlAuth && !mlKeys)return install?-1:0;
    if(mlKeys && group) {
        if(params->link_id<0 || params->link_id>=BS_ML_LINKS ||
           !(driver->mlInfo.accepted&BIT(params->link_id)))return install?-1:0;
    } else if(params->link_id!=-1)return -1;
    if(!group && params->key_flag!=(install?KEY_FLAG_PAIRWISE_RX_TX:KEY_FLAG_PAIRWISE))return bigsurf_key_refused(driver,params,__LINE__,0);
    if(install) {
        if(!driver->associated || params->key_len!=16 || !params->key ||
           (params->seq_len && params->seq_len!=6) || (params->seq_len && !params->seq) ||
           (!group && params->key_idx))return bigsurf_key_refused(driver,params,__LINE__,0);
        if(integrity) {
            if(!pmf || !group || (params->key_idx>5 && !mlKeys) || params->set_tx || params->alg!=WPA_ALG_BIP_CMAC_128)return bigsurf_key_refused(driver,params,__LINE__,0);
        } else if(params->key_idx>3 || params->alg!=WPA_ALG_CCMP)return bigsurf_key_refused(driver,params,__LINE__,0);
    } else if(params->key_len || params->seq_len)return bigsurf_key_refused(driver,params,__LINE__,0);
    const u8 broadcast[]={255,255,255,255,255,255};
    if(group) {
        if((install && !params->addr) || (params->addr && os_memcmp(params->addr,broadcast,6)))return bigsurf_key_refused(driver,params,__LINE__,0);
    } else if(!params->addr || (params->addr[0]&1))return bigsurf_key_refused(driver,params,__LINE__,0);
    // Upstream also clears unsupported BIGTK/Extended-Key-ID slots. IGTK
    // deletion reaches the kernel only for a negotiated PMF association.
    if(!install && ((params->key_idx>5 && !mlKeys) || (integrity && !pmf) || (!group && params->key_idx)))return 0;
    // wpa_clear_keys names the next BSS before authenticating with it: there
    // is no station, so no key (cfg80211 answers -ENOENT, which upstream ignores).
    const u8 *peer=mlKeys?driver->mlInfo.ap.address:driver->authPeer;
    if(!group && os_memcmp(params->addr,peer,6))return install?bigsurf_key_refused(driver,params,__LINE__,0):0;
    // Confirmed radio-off stop already erased every kernel key; nothing to send.
    if(driver->radioStage)return install?-1:0;
    struct BSMlKey request={0};
    struct BSSupplicantKey *key=&request.key;
    key->lease.version=BS_SUPPLICANT_ABI_VERSION;key->lease.size=sizeof(key->lease);
    key->lease.generation=driver->transport.status.generation;key->action=install;
    key->index=params->key_idx;key->group=group;os_memcpy(key->peer,group?broadcast:params->addr,6);
    if(install) {
        os_memcpy(key->material,params->key,16);
        for(size_t i=0;i<params->seq_len;++i)key->receivePn|=(uint64_t)params->seq[i]<<(8*i);
    }
    IOReturn result;
    if(mlKeys) {
        key->lease=driver->mlInfo.query.lease;
        request.cookie=driver->mlInfo.query.cookie;
        request.linkId=params->link_id;
        result=BSDriverMlKey(&driver->transport,&request);
    } else result=BSDriverKey(&driver->transport,key);
    bigsurf_erase(&request,sizeof(request));
    if(result!=kIOReturnSuccess){bigsurf_key_refused(driver,params,__LINE__,result);return bigsurf_submission_failed(driver);}
    return 0;
}
static int bigsurf_port(void *private,int authorized) {
    struct bigsurf_driver *driver=private;
    if((authorized && driver->mlAuth && !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_KEYS)) ||
       driver->failed || (authorized!=0 && authorized!=1) || (authorized && !driver->associated) ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PORT))return -1;
    // The EAPOL state machine can grant the cached SAE PMK before M1.
    // For an MLD, wait for hostap's WPA_COMPLETED operstate notification.
    if(authorized && driver->mlAuth && (!driver->mlCompleted || driver->portAuthorized))return 0;
    if(driver->radioStage)return 0; // Radio-off stop already closed the port.
    struct BSSupplicantPort request={{BS_SUPPLICANT_ABI_VERSION,sizeof(request.lease),driver->transport.status.generation},(uint32_t)authorized,0};
    if(BSDriverPort(&driver->transport,&request)!=kIOReturnSuccess) {
        return bigsurf_submission_failed(driver);
    }
    driver->portAuthorized=authorized;
    struct os_reltime now,elapsed;
    if(authorized && driver->roamTiming && !os_get_reltime(&now)) {
        os_reltime_sub(&now,&driver->roamStarted,&elapsed);driver->roamTiming=0;
        wpa_msg(driver->context,MSG_INFO,"BIGSURF-ROAM-DONE to=" MACSTR " ms=%ld",MAC2STR(driver->authPeer),
                (long)(elapsed.sec*1000+elapsed.usec/1000));
    }
    return 0;
}
static int bigsurf_operstate(void *private,int up) {
    struct bigsurf_driver *driver=private;
    if(!driver->mlAuth || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_KEYS))return 0;
    driver->mlCompleted=up;
    return up || driver->portAuthorized?bigsurf_port(private,up):0;
}
static void bigsurf_reset_exchange(struct bigsurf_driver *driver) {
    os_memset(driver->auth,0,sizeof(driver->auth));driver->authRead=driver->authCount=0;
    driver->authInFlight=driver->authenticating=driver->authAlgorithm=driver->authCompleted=0;
    driver->mlAuth=driver->mlCompleted=driver->mlReconfigured=0;os_memset(&driver->mlSetup,0,sizeof(driver->mlSetup));os_memset(&driver->mlInfo,0,sizeof(driver->mlInfo));
    driver->authCookie=0;driver->authFrequency=0;os_memset(driver->authPeer,0,sizeof(driver->authPeer));
    driver->associationRequested=driver->associationSubmitted=driver->associationTxDone=driver->associationTxAck=0;
    driver->associationCompleted=driver->associated=driver->associationRequestReceived=0;
    os_memset(&driver->association,0,sizeof(driver->association));
    os_memset(driver->associationRequestIEs,0,sizeof(driver->associationRequestIEs));driver->associationRequestIELength=0;
    os_memset(driver->eapol,0,sizeof(driver->eapol));driver->eapolRead=driver->eapolCount=0;driver->eapolCookie=0;
    os_memset(driver->management,0,sizeof(driver->management));driver->managementRead=driver->managementCount=0;driver->managementCookie=0;
    os_memset(driver->roamPrevious,0,sizeof(driver->roamPrevious));driver->roamPreviousValid=driver->portAuthorized=driver->roamTiming=0;
    driver->lastSignalEvent=0;
}
static int bigsurf_epoch_transition(struct bigsurf_driver *driver,uint64_t previous) {
    if(previous==UINT64_MAX ||
       BSDriverRefresh(&driver->transport)!=kIOReturnSuccess || !driver->transport.status.bound ||
       driver->transport.status.authorized || driver->transport.status.generation!=previous+1)return 0;
    struct BSSupplicantEvent event;struct BSSupplicantDisconnected loss;
    if(BSDriverReadEvent(&driver->transport,&event)!=kIOReturnSuccess || event.flags || event.link)return 0;
    if(event.kind==BS_SUPPLICANT_EVENT_RECOVERY) {
        struct BSSupplicantRecovery recovery;
        if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_RECOVERY) ||
           event.length!=sizeof(recovery) || event.frequency)return 0;
        os_memcpy(&recovery,event.data,sizeof(recovery));
        if(recovery.previousGeneration!=previous || !recovery.attempt || recovery.attempt>3 ||
           (recovery.reason!=BS_SUPPLICANT_RECOVERY_FIRMWARE && recovery.reason!=BS_SUPPLICANT_RECOVERY_TIMEOUT &&
            recovery.reason!=BS_SUPPLICANT_RECOVERY_THERMAL))return 0;
        driver->thermalRecovery=recovery.reason==BS_SUPPLICANT_RECOVERY_THERMAL;
        if(driver->thermalRecovery &&
           (!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_THERMAL_RECOVERY) ||
            os_get_reltime(&driver->recoveryStarted)))return 0;
        bigsurf_reset_exchange(driver);bigsurf_clear(driver);
        driver->scanning=driver->localDisconnect=driver->remoteDisconnect=driver->disconnectScan=0;
        driver->recoveryStage=1;
        eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        return 1;
    }
    const int regulatory=event.kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS;
    if(regulatory && !driver->authenticating) {
        if(event.length!=sizeof(loss) || event.frequency)return 0;
        os_memcpy(&loss,event.data,sizeof(loss));
        if(loss.previousGeneration!=previous || loss.source!=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY ||
           loss.reason!=BS_SUPPLICANT_REGULATORY_REASON || loss.reserved[0] || loss.reserved[1])return 0;
        for(unsigned i=0;i<ETH_ALEN;++i)if(loss.peer[i])return 0;
        // Discovery/idle has no AP to deauthenticate. Reuse only the upstream
        // interface cleanup sequence, not firmware-fault reasons/retry budgets.
        bigsurf_reset_exchange(driver);bigsurf_clear(driver);
        driver->scanning=driver->localDisconnect=driver->remoteDisconnect=driver->disconnectScan=0;
        driver->thermalRecovery=0;driver->recoveryStage=1;
        eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        return 1;
    }
    if(!driver->authenticating || (!regulatory && event.kind!=BS_SUPPLICANT_EVENT_DISCONNECTED) ||
       event.length!=sizeof(loss) || event.frequency!=driver->authFrequency)return 0;
    os_memcpy(&loss,event.data,sizeof(loss));
    if(loss.previousGeneration!=previous || !loss.reason || loss.reason>65535 ||
       (regulatory ? (loss.source!=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY || loss.reason!=BS_SUPPLICANT_REGULATORY_REASON) : loss.source>2) ||
       loss.reserved[0] || loss.reserved[1] || os_memcmp(loss.peer,driver->authPeer,ETH_ALEN))return 0;
    // A connected scan dies with the stopped epoch; it is still reported
    // (aborted) after the loss, so upstream's scan radio work completes.
    driver->disconnectScan=driver->scanning;
    bigsurf_reset_exchange(driver);driver->scanning=driver->localDisconnect=0;
    driver->remoteDisconnect=1;driver->disconnectSource=loss.source;driver->disconnectReason=loss.reason;
    os_memcpy(driver->disconnectPeer,loss.peer,ETH_ALEN);
    eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
    return 1;
}
/* RADIO_OFF is valid only as the first event of the epoch created by this
 * backend's own OFF request (or by a refused ON that re-confirmed OFF). */
static int bigsurf_radio_transition(struct bigsurf_driver *driver,uint64_t previous) {
    if(previous==UINT64_MAX || !driver->transport.status.bound || driver->transport.status.authorized ||
       driver->transport.status.generation!=previous+1)return 0;
    struct BSSupplicantEvent event;struct BSSupplicantDisconnected loss;
    if(BSDriverReadEvent(&driver->transport,&event)!=kIOReturnSuccess || event.kind!=BS_SUPPLICANT_EVENT_RADIO_OFF ||
       event.flags || event.link || event.length!=sizeof(loss))return 0;
    os_memcpy(&loss,event.data,sizeof(loss));
    if(loss.previousGeneration!=previous || loss.source!=BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF ||
       loss.reason!=BS_SUPPLICANT_RADIO_OFF_REASON || loss.reserved[0] || loss.reserved[1])return 0;
    if(driver->authenticating) {
        if(event.frequency!=driver->authFrequency || os_memcmp(loss.peer,driver->authPeer,ETH_ALEN))return 0;
    } else {
        if(event.frequency)return 0;
        for(unsigned i=0;i<ETH_ALEN;++i)if(loss.peer[i])return 0;
    }
    // Old queues/cookies/scan results die with the stopped epoch. Upstream's
    // interface-disable path reports the disassociation; no reconnect follows.
    bigsurf_reset_exchange(driver);bigsurf_clear(driver);
    driver->scanning=driver->localDisconnect=driver->remoteDisconnect=driver->disconnectScan=0;
    driver->recoveryStage=driver->thermalRecovery=0;driver->radioStage=1;
    eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
    return 1;
}
/* Upstream radio_disable (ctrl_iface "SET radio_disabled"). OFF is never a
 * DISCONNECT or a supplicant stop: the kernel stops firmware, retires keys and
 * keeps the radio off until an explicit ON, across service restarts. */
static int bigsurf_radio_disable(void *private,int disabled) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || (disabled!=0 && disabled!=1))return -1;
    // A kernel without radio power control cannot honour OFF. ON is its only state.
    if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER))return disabled?-1:0;
    const int off=driver->radioStage==1 || driver->radioStage==2;
    if(disabled==off)return 0; // FLUSH requests ON; an ON radio needs no epoch.
    const uint64_t previous=driver->transport.status.generation;
    struct BSSupplicantRadio request={{BS_SUPPLICANT_ABI_VERSION,sizeof(request.lease),previous},
        disabled?BS_SUPPLICANT_RADIO_INTENT_OFF:BS_SUPPLICANT_RADIO_INTENT_ON,0};
    const IOReturn result=BSDriverRadio(&driver->transport,&request);
    if(result==kIOReturnSuccess) {
        if(disabled)return bigsurf_radio_transition(driver,previous)?0:bigsurf_radio_fault(driver);
        if(driver->transport.status.generation==previous){driver->radioStage=driver->radioStage==1?4:3;return 0;}
        // ON accepted, but a policy update during startup completed as a typed
        // regulatory reset; adopt it like any other quiesced replacement epoch.
        if(!bigsurf_epoch_transition(driver,previous))return bigsurf_radio_fault(driver);
        driver->radioStage=0;return 0;
    }
    if(BSDriverRefresh(&driver->transport)!=kIOReturnSuccess)return bigsurf_radio_fault(driver);
    if(driver->transport.status.generation==previous) {
        // Busy/NotReady (e.g. thermal holdoff) leaves the radio unchanged. A
        // rejected lease means this backend no longer owns the connection.
        return result==kIOReturnNotPermitted || !driver->transport.status.bound?bigsurf_radio_fault(driver):-1;
    }
    // A refused ON whose firmware was touched is stopped again under OFF.
    if(!disabled && bigsurf_radio_transition(driver,previous))return -1;
    return bigsurf_radio_fault(driver); // Fatal ERROR or quarantined stop.
}
static int bigsurf_deauthenticate(void *private,const u8 *peer,u16 reason) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || !peer || !reason || (peer[0]&1) ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_DEAUTHENTICATE))return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=peer[i];if(!any)return -1;
    // The confirmed reset has already removed every station and traffic key.
    // Upstream interface-disable cleanup must not create another epoch.
    if(driver->recoveryStage || driver->radioStage)return 0;
    // A failed in-flight key/EAPOL operation can make upstream request local
    // deauth before the already completed peer loss is delivered. No second
    // epoch or transmission is needed, and its original reason is retained.
    if(driver->remoteDisconnect)return os_memcmp(peer,driver->disconnectPeer,6)?-1:0;
    u8 linkPeer[ETH_ALEN];
    if(driver->mlAuth && !os_memcmp(peer,driver->mlSetup.ap.address,6)) {
        os_memcpy(linkPeer,driver->authPeer,6);peer=linkPeer;
    }
    if(driver->authenticating && os_memcmp(peer,driver->authPeer,6))return -1;
    if(bigsurf_leave(driver,peer,reason,0)<0)return -1;
    driver->disconnectScan=driver->scanning;driver->scanning=0;
    driver->localDisconnect=1;driver->disconnectReason=reason;os_memcpy(driver->disconnectPeer,peer,6);
    return 0;
}
/* mac80211 (ieee80211_rx_mgmt_auth) ends an authentication the AP refused: it
 * destroys the auth data, the station and the channel, and keeps waiting only
 * for SAE anti-clogging and the H2E/SAE-PK commit statuses upstream answers. */
static int bigsurf_auth_refused(u16 algorithm,u16 transaction,u16 status) {
    if(status==WLAN_STATUS_SUCCESS)return 0;
    if(algorithm==WLAN_AUTH_SAE && (status==WLAN_STATUS_ANTI_CLOGGING_TOKEN_REQ ||
       (transaction==1 && (status==WLAN_STATUS_SAE_HASH_TO_ELEMENT || status==WLAN_STATUS_SAE_PK))))return 0;
    return 1;
}
/* Upstream's SME ends a refused attempt without a deauthenticate request
 * (sme_event_auth), so the driver ends it as mac80211 does. Otherwise
 * authenticating stays set: every scan and every other peer is refused until
 * a radio cycle (#509). The kernel's one reset is the local deauthentication;
 * its frame is the one mac80211 sends when it aborts an authentication. The
 * AUTH event itself tells upstream, so no deferred DEAUTH event follows. */
static void bigsurf_end_refused_auth(struct bigsurf_driver *driver) {
    u8 peer[ETH_ALEN];os_memcpy(peer,driver->authPeer,ETH_ALEN);
    if(!bigsurf_deauthenticate(driver,peer,WLAN_REASON_PREV_AUTH_NOT_VALID))driver->localDisconnect=0;
}
static void bigsurf_observe(struct bigsurf_driver *driver,const struct BSSupplicantEvent *event) {
    const u8 *frame=event->data;
    if(event->length<36 || event->length>BS_SUPPLICANT_MAX_FRAME || event->frequency<2400 ||
       event->frequency>7125 || (frame[0]!=0x80 && frame[0]!=0x50) || (frame[16]&1))return;
    const size_t length=event->length-36;
    for(size_t pos=0;pos<length;) {
        if(length-pos<2 || frame[36+pos+1]>length-pos-2)return;
        pos+=2+frame[36+pos+1];
    }
    size_t index;
    for(index=0;index<driver->count;++index)
        if(driver->bss[index].result->freq==(int)event->frequency &&
           !os_memcmp(driver->bss[index].result->bssid,frame+16,ETH_ALEN))break;
    const int probe=frame[0]==0x50;
    const uint32_t mlFlags=event->flags;
    // A direct observation (including an ordinary same-BSSID sighting)
    // outranks any per-STA profile for this channel in the same logical scan.
    if(index<driver->count && (mlFlags&BS_SCAN_ML_PROFILE) &&
       driver->bss[index].scanGeneration==driver->scanGeneration &&
       !(driver->bss[index].mlFlags&BS_SCAN_ML_PROFILE))return;
    // An unheard associated BSS can occupy a slot even after the scan
    // fills. Capacity limits individual results, never firmware completion.
    if(index==BS_SUPPLICANT_MAX_SCAN_BSS)return;
    struct bigsurf_bss *bss=&driver->bss[index];
    // cfg80211_update_known_bss retains probe response IEs for a hidden SSID,
    // but every sighting refreshes the timestamp and signal used by the SME.
    if(index==driver->count || (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_BSS_SELECTION) || !bss->probe || probe) {
        struct wpa_scan_res *result=os_zalloc(sizeof(*result)+length);
        if(!result)return;
        os_memcpy(result->bssid,frame+16,ETH_ALEN);result->freq=event->frequency;
        // Upstream reads RSN/rates from the primary block even for beacon-only BSSes.
        result->ie_len=length;os_memcpy(result+1,frame+36,length);
        if(index==driver->count)++driver->count;else os_free(bss->result);
        bss->result=result;bss->probe=probe;
        bss->nontransmitted=0;
        for(size_t pos=36;pos<event->length;pos+=2+frame[pos+1])
            if(frame[pos]==85 && frame[pos+1] && frame[pos+2])bss->nontransmitted=1;
        bss->scanGeneration=driver->scanGeneration;bss->mlFlags=mlFlags;
        if(!(mlFlags&(BS_SCAN_ML_REPORTER|BS_SCAN_ML_PROFILE)) ||
           !BSMlBssInfo(frame+36,length,&bss->ml))bss->mlFlags=0;
    }
    struct wpa_scan_res *result=bss->result;
    result->beacon_int=WPA_GET_LE16(frame+32);result->caps=WPA_GET_LE16(frame+34);
    result->tsf=WPA_GET_LE64(frame+24);result->level=event->signalDbm;
    result->flags=WPA_SCAN_LEVEL_DBM|WPA_SCAN_NOISE_INVALID|WPA_SCAN_QUAL_INVALID;
    if(event->signalDbm<=-127 || event->signalDbm>0)result->flags|=WPA_SCAN_LEVEL_INVALID;
    os_get_reltime(&driver->bss[index].seen);
}
// Follow wpa_supplicant_ml_probe_ie. The reporting AP answers the request
// on its own frequency with complete profiles for the requested sparse IDs.
static void bigsurf_ml_target(struct BSMlProbeTarget *target,const struct bigsurf_bss *bss,u16 missing) {
    u8 *ie=target->ie;
    os_memcpy(target->bssid,bss->result->bssid,ETH_ALEN);
    ie[0]=255;ie[2]=107;ie[3]=bss->nontransmitted?1:17;ie[4]=0;
    ie[5]=bss->nontransmitted?1:2;
    unsigned pos=6;
    if(!bss->nontransmitted)ie[pos++]=0;
    for(unsigned id=0;id<15;++id)if(missing&(1U<<id)) {
        ie[pos++]=0;ie[pos++]=2;ie[pos++]=0x10|id;ie[pos++]=0;
    }
    ie[1]=pos-2;target->length=pos;
}

// hostapd handle_probe_req suppresses wildcard responses for hidden networks.
// Use the reporter's advertised name, or a name the SME bound to this exact
// BSSID for this survey. A list of saved SSIDs cannot identify a hidden BSS.
static int bigsurf_ml_probe_ssid(const struct bigsurf_driver *driver,const struct wpa_scan_res *bss,
                                struct BSSupplicantScanSsid *out) {
    const u8 *ies=(const u8 *)(bss+1);
    static const u8 zeros[32];
    for(size_t pos=0;pos<bss->ie_len;pos+=2+ies[pos+1]) {
        if(ies[pos]!=WLAN_EID_SSID)continue;
        size_t length=ies[pos+1];
        if(length>sizeof(out->data))return 0;
        if(length && os_memcmp(ies+pos+2,zeros,length)) {
            out->length=length;
            os_memcpy(out->data,ies+pos+2,length);
            return 1;
        }
        break;
    }
    if(!driver->scanName.length || os_memcmp(driver->scanNamedBssid,bss->bssid,ETH_ALEN))return 0;
    *out=driver->scanName;
    return 1;
}

// Keep the initial survey and directed responses in one SME result set.
// Submit at most once per AP MLD per survey; an unanswered probe can be
// retried on the next scan. A passive survey never starts active discovery.
static int bigsurf_probe_missing(struct bigsurf_driver *driver) {
    if(!driver->activeDiscovery)return 0;
    for(size_t i=0;i<driver->count;++i) {
        struct bigsurf_bss *bss=&driver->bss[i];
        if(bss->scanGeneration!=driver->scanGeneration || !(bss->mlFlags&BS_SCAN_ML_REPORTER) ||
           bss->mlAttempted)continue;
        u16 missing=(u16)bss->mlFlags;
        for(size_t j=0;missing && j<driver->count;++j) {
            const struct bigsurf_bss *other=&driver->bss[j];
            if(other->scanGeneration!=driver->scanGeneration || !other->mlFlags ||
               os_memcmp(other->ml.address,bss->ml.address,ETH_ALEN))continue;
            missing&=~(1U<<other->ml.linkId);
            if(other->mlAttempted==2)missing=0;
        }
        if(!missing)continue;
        struct BSSupplicantMlProbe request;
        os_memset(&request,0,sizeof(request));
        request.scan.lease=(struct BSSupplicantRequest){BS_SUPPLICANT_ABI_VERSION,sizeof(request.scan.lease),driver->transport.status.generation};
        request.scan.frequencyCount=request.scan.ssidCount=1;
        request.scan.frequencies[0]=bss->result->freq;
        if(!bigsurf_ml_probe_ssid(driver,bss->result,&request.scan.ssids[0]))continue;
        bss->mlAttempted=1;
        bigsurf_ml_target(&request.target,bss,missing);
        if(BSDriverMlProbe(&driver->transport,&request)==kIOReturnSuccess) {
            bss->mlAttempted=2;
            os_get_reltime(&driver->scanStarted);
            return 1;
        }
    }
    return 0;
}
static struct hostapd_hw_modes *bigsurf_hw_features(void *private,u16 *num_modes,u16 *flags,
                                                   u8 *dfs,char *alpha2,size_t alpha2_len) {
    struct bigsurf_driver *driver=private;
    struct BSSupplicantChannels table;
    *num_modes=0;*flags=0;*dfs=0;
    if(alpha2 && alpha2_len)alpha2[0]=0;
    if(driver->failed || BSDriverChannels(&driver->transport,&table)!=kIOReturnSuccess)return NULL;
    struct hostapd_hw_modes *modes=os_calloc(2,sizeof(*modes));
    if(!modes)return NULL;
    for(unsigned band=0;band<2;++band) {
        unsigned count=0;
        for(unsigned i=0;i<table.count;++i)if((table.channels[i].number>14)==(int)band)++count;
        if(!count)continue;
        struct hostapd_hw_modes *mode=&modes[*num_modes];
        mode->mode=band?HOSTAPD_MODE_IEEE80211A:HOSTAPD_MODE_IEEE80211G;
        mode->num_channels=count;
        mode->num_rates=band?table.rateCount5G:table.rateCount2G;
        mode->channels=os_calloc(count,sizeof(*mode->channels));
        mode->rates=os_calloc(mode->num_rates,sizeof(*mode->rates));
        ++*num_modes; /* include partially allocated mode in failure cleanup */
        if(!mode->channels || !mode->rates)goto fail;
        const uint32_t *rates=band?table.rates5G:table.rates2G;
        for(int i=0;i<mode->num_rates;++i)mode->rates[i]=rates[i];
        unsigned next=0;
        for(unsigned i=0;i<table.count;++i) {
            const struct BSSupplicantChannel *in=&table.channels[i];
            if((in->number>14)!=(int)band)continue;
            struct hostapd_channel_data *out=&mode->channels[next++];
            out->chan=in->number;out->freq=in->frequency;
            if(in->flags&BS_SUPPLICANT_CHANNEL_DISABLED)out->flag|=HOSTAPD_CHAN_DISABLED;
            if(in->flags&BS_SUPPLICANT_CHANNEL_NO_IR)out->flag|=HOSTAPD_CHAN_NO_IR;
            if(in->flags&BS_SUPPLICANT_CHANNEL_RADAR)out->flag|=HOSTAPD_CHAN_RADAR;
        }
    }
    driver->channels=table;
    return modes; /* upstream free_hw_features owns modes, rates and channels */
fail:
    for(unsigned i=0;i<*num_modes;++i){os_free(modes[i].channels);os_free(modes[i].rates);}
    os_free(modes);*num_modes=0;return NULL;
}
static void bigsurf_poll(void *eloop_context,void *timeout_context) {
    (void)timeout_context;struct bigsurf_driver *driver=eloop_context;
    if(driver->failed) {
        if(driver->faultPending){bigsurf_fault(driver);return;}
        if(driver->disablePending) {
            // Last callback of this backend; polling stops here. Upstream
            // ignores later driver events, refuses scans and leaves state
            // INTERFACE_DISABLED until the broker replaces the supplicant.
            driver->disablePending=0;wpa_supplicant_event(driver->context,EVENT_INTERFACE_DISABLED,NULL);
        }
        return;
    }
    /* Observe live MCC changes once per second, not on every register/event.
     * Upstream frees and re-fetches its hw.modes on this event. The kernel
     * validates every scan against its current map even inside this interval. */
    if(driver->channels.version && ++driver->channelPoll>=50) {
        struct BSSupplicantChannels current;driver->channelPoll=0;
        if(BSDriverChannels(&driver->transport,&current)==kIOReturnSuccess &&
           os_memcmp(&current,&driver->channels,sizeof(current))) {
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            /* Upstream ignores this event while disabled. Only the actual
             * get_hw_feature_data callback marks the snapshot consumed, so
             * re-enable still sees any MCC replacement it missed. */
            wpa_supplicant_event(driver->context,EVENT_CHANNEL_LIST_CHANGED,&data);return;
        }
    }
    if(driver->recoveryStage) {
        const int disabled=driver->recoveryStage==1;
        if(!disabled && driver->thermalRecovery) {
            struct os_reltime now;
            if(os_get_reltime(&now) || os_reltime_before(&now,&driver->recoveryStarted)) {
                bigsurf_note_failure(driver,BIGSURF_FAILURE_THERMAL,0);bigsurf_fault(driver);return;
            }
            if(!os_reltime_expired(&now,&driver->recoveryStarted,BS_SUPPLICANT_THERMAL_HOLDOFF_SECONDS)) {
                eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);return;
            }
            driver->thermalRecovery=0;
        }
        driver->recoveryStage=disabled?2:0;
        eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        // Upstream clears radio work/RSN on disable, then requests a fresh scan
        // on enable. No old driver request is resubmitted. Callback may deinit.
        wpa_supplicant_event(driver->context,disabled?EVENT_INTERFACE_DISABLED:EVENT_INTERFACE_ENABLED,NULL);return;
    }
    if(driver->radioStage==1 || driver->radioStage==3 || driver->radioStage==4) {
        // Delivered after ctrl_iface finished its own INACTIVE update, so OFF
        // ends in INTERFACE_DISABLED (no scans) and ON re-enables from there.
        const int disabled=driver->radioStage!=3;
        driver->radioStage=driver->radioStage==1?2:driver->radioStage==4?3:0;
        eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        wpa_supplicant_event(driver->context,disabled?EVENT_INTERFACE_DISABLED:EVENT_INTERFACE_ENABLED,NULL);return;
    }
    if(driver->remoteDisconnect) {
        driver->remoteDisconnect=0;u8 peer[ETH_ALEN];os_memcpy(peer,driver->disconnectPeer,ETH_ALEN);
        union wpa_event_data data;os_memset(&data,0,sizeof(data));
        const int disassoc=driver->disconnectSource==1;
        if(disassoc){data.disassoc_info.addr=peer;data.disassoc_info.reason_code=driver->disconnectReason;}
        else {data.deauth_info.addr=peer;data.deauth_info.reason_code=driver->disconnectReason;
              data.deauth_info.locally_generated=driver->disconnectSource==2 ||
                  driver->disconnectSource==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;}
        eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        wpa_supplicant_event(driver->context,disassoc?EVENT_DISASSOC:EVENT_DEAUTH,&data);return;
    }
    // Like driver_nl80211's scan timeout: upstream waits for EVENT_SCAN_RESULTS
    // indefinitely, so an accepted scan that never completes would leave it in
    // SCANNING for good. Report it aborted and name it.
    if(driver->scanning) {
        struct os_reltime now;
        if(!os_get_reltime(&now) && os_reltime_expired(&now,&driver->scanStarted,BIGSURF_SCAN_TIMEOUT_SECONDS)) {
            wpa_msg(driver->context,MSG_INFO,"BIGSURF-SCAN-TIMEOUT no completion after %d s; reporting the scan aborted",BIGSURF_SCAN_TIMEOUT_SECONDS);
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            bigsurf_complete(driver,1);return; // callback may deinitialize the driver (deinit cancels the poll)
        }
    }
    if(driver->disconnectScan) {
        driver->disconnectScan=0;eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        bigsurf_complete(driver,1);return;
    }
    if(driver->localDisconnect) {
        driver->localDisconnect=0;u8 peer[ETH_ALEN];os_memcpy(peer,driver->disconnectPeer,6);
        union wpa_event_data data;os_memset(&data,0,sizeof(data));
        data.deauth_info.addr=peer;data.deauth_info.reason_code=driver->disconnectReason;data.deauth_info.locally_generated=1;
        eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        wpa_supplicant_event(driver->context,EVENT_DEAUTH,&data);return;
    }
    const int sent=bigsurf_send_auth(driver);
    if(sent==-2 && driver->associationRequested) {
        // The final authentication TX completed after associate() returned.
        // Report a stale/unusable candidate without closing the service lease.
        u8 peer[ETH_ALEN];os_memcpy(peer,driver->authPeer,ETH_ALEN);
        union wpa_event_data data;os_memset(&data,0,sizeof(data));
        data.assoc_reject.bssid=peer;data.assoc_reject.status_code=WLAN_STATUS_UNSPECIFIED_FAILURE;
        bigsurf_end_association_attempt(driver);
        eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
        wpa_supplicant_event(driver->context,EVENT_ASSOC_REJECT,&data);return;
    }
    if(sent<0) {
        if(!bigsurf_epoch_transition(driver,driver->transport.status.generation)) {
            bigsurf_note_failure(driver,BIGSURF_FAILURE_SUBMISSION,0);bigsurf_fault(driver);
        }
        return;
    }
    for(unsigned budget=0;budget<32;++budget) {
        struct BSSupplicantEvent event;
        const uint64_t generation=driver->transport.status.generation;
        IOReturn status=BSDriverReadEvent(&driver->transport,&event);
        if(status==kIOReturnNotReady)break;
        if(status==kIOReturnNotPermitted && bigsurf_epoch_transition(driver,generation))return;
        if(status!=kIOReturnSuccess || event.kind==BS_SUPPLICANT_EVENT_ERROR ||
           event.kind==BS_SUPPLICANT_EVENT_STATE || event.kind==BS_SUPPLICANT_EVENT_DISCONNECTED || event.kind==BS_SUPPLICANT_EVENT_RECOVERY) {
            if(status!=kIOReturnSuccess)bigsurf_note_failure(driver,BIGSURF_FAILURE_TRANSPORT,0);
            else if(event.kind==BS_SUPPLICANT_EVENT_ERROR)bigsurf_note_failure(driver,BIGSURF_FAILURE_KERNEL,event.flags);
            bigsurf_fault(driver);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_LINK_REMOVED || event.kind==BS_SUPPLICANT_EVENT_LINK_SETUP) {
            union wpa_event_data data;
            struct BSMlChange change;
            const int added=event.kind==BS_SUPPLICANT_EVENT_LINK_SETUP;
            if(event.length<sizeof(change) || event.length>sizeof(event.data)){bigsurf_fault(driver);return;}
            os_memcpy(&change,event.data,sizeof(change));
            if(!driver->associated || !driver->mlAuth || change.cookie!=driver->mlInfo.query.cookie)continue;
            const u8 *body=event.data+sizeof(change);
            const size_t length=event.length-sizeof(change);
            const u16 previous=driver->mlInfo.accepted;
            if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_RECONFIG) ||
               change.reserved || event.link || !event.flags || (event.flags&~driver->mlInfo.requested) ||
               change.assocLink>=BS_ML_LINKS || !(change.accepted&BIT(change.assocLink)) ||
               (change.accepted^previous)!=event.flags ||
               (added ? (!event.frequency || (change.accepted&event.flags)!=event.flags || length<5 || body[0]!=1 ||
                         event.flags!=BIT(body[1]&15) || WPA_GET_LE16(body+2) || length<5U+body[4]) :
                        ((change.accepted&event.flags) || event.frequency || length))) {
                bigsurf_fault(driver);return;
            }
            driver->mlInfo.accepted=change.accepted;driver->mlInfo.ap.id=change.assocLink;
            driver->mlInfo.tidLinks=change.tidLinks;driver->mlInfo.disabled=change.disabled;driver->mlReconfigured=1;
            os_memset(&data,0,sizeof(data));
            if(added) {
                driver->mlInfo.links[body[1]&15].frequency=event.frequency;
                data.reconfig_info.added_links=event.flags;
                data.reconfig_info.count=1;data.reconfig_info.status_list=body+1;
                data.reconfig_info.resp_ie=body+4;data.reconfig_info.resp_ie_len=length-4;
            }
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,added?EVENT_SETUP_LINK_RECONFIG:EVENT_LINK_RECONFIG,&data);
            bigsurf_erase(event.data,event.length);return;
        }
        const unsigned expectedLink=driver->mlAuth && BSLinkScopedEvent(event.kind)?driver->mlSetup.ap.id+1U:0;
        // After setup, data and robust management can complete on either
        // affiliated station. Auth and assoc still belong to the SME link.
        const struct BSMlLinkInfo *affiliate=NULL;
        if(driver->mlAuth && driver->associated && event.link && event.link<=BS_ML_LINKS &&
           (driver->mlInfo.accepted&BIT(event.link-1)) &&
           (event.kind==BS_SUPPLICANT_EVENT_EAPOL_RX || event.kind==BS_SUPPLICANT_EVENT_EAPOL_TX ||
            event.kind==BS_SUPPLICANT_EVENT_MGMT_RX || event.kind==BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT ||
            event.kind==BS_SUPPLICANT_EVENT_MGMT_TX))
            affiliate=&driver->mlInfo.links[event.link-1];
        if(!affiliate && event.link!=expectedLink){bigsurf_fault(driver);return;}
        const unsigned frequency=affiliate?affiliate->frequency:driver->authFrequency;
        const u8 *peer=affiliate?affiliate->bssid:driver->authPeer;
        const u8 *local=affiliate?affiliate->local:driver->transport.identity.address;
        if(event.kind==BS_SUPPLICANT_EVENT_MGMT_TX) {
            struct BSSupplicantTxResult result;
            if(event.length!=sizeof(result) || (event.flags&~1U) || event.frequency ||
               !driver->managementCount){bigsurf_fault(driver);return;}
            os_memcpy(&result,event.data,sizeof(result));
            if(result.cookie!=driver->management[driver->managementRead].cookie){bigsurf_fault(driver);return;}
            struct BSSupplicantManagement finished=driver->management[driver->managementRead];
            os_memset(&driver->management[driver->managementRead],0,sizeof(finished));
            driver->managementRead=(driver->managementRead+1)%BIGSURF_AUTH_QUEUE;--driver->managementCount;
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            data.tx_status.type=0;data.tx_status.stype=13;data.tx_status.dst=finished.frame+4;
            data.tx_status.data=finished.frame;data.tx_status.data_len=finished.length;
            data.tx_status.ack=event.flags&1;data.tx_status.link_id=(int)event.link-1;
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,EVENT_TX_STATUS,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT || event.kind==BS_SUPPLICANT_EVENT_MGMT_RX) {
            const u8 *p=event.data;const int unprotected=event.kind==BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT;
            // Without PMF the kernel reports 802.11k/v actions plain (flags 0).
            const int pmf=driver->association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF,plain=!unprotected && !pmf;
            if(!driver->associated ||
               event.frequency!=frequency || event.length<26 || event.length>BS_SUPPLICANT_MAX_FRAME ||
               (plain ? (!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ACTION_FRAMES) || event.flags ||
                         p[0]!=0xd0 || (p[24]!=5 && p[24]!=10)) :
                (!pmf || !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF) || event.flags!=(unprotected?0U:1U))) ||
               (p[1]&~0x38U) || (p[22]&15) ||
               os_memcmp(p+10,peer,6) || os_memcmp(p+16,peer,6) ||
               (!(p[4]&1) && os_memcmp(p+4,local,6)) ||
               (unprotected?(p[0]!=0xc0 && p[0]!=0xa0):p[0]!=0xd0)){bigsurf_fault(driver);return;}
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            enum wpa_event_type kind=EVENT_RX_MGMT;
            if(unprotected && p[0]==0xc0) {
                kind=EVENT_UNPROT_DEAUTH;data.unprot_deauth.sa=p+10;data.unprot_deauth.da=p+4;
                data.unprot_deauth.reason_code=WPA_GET_LE16(p+24);
            } else if(unprotected) {
                kind=EVENT_UNPROT_DISASSOC;data.unprot_disassoc.sa=p+10;data.unprot_disassoc.da=p+4;
                data.unprot_disassoc.reason_code=WPA_GET_LE16(p+24);
            } else {
                data.rx_mgmt.frame=p;data.rx_mgmt.frame_len=event.length;data.rx_mgmt.freq=event.frequency;
                data.rx_mgmt.ssi_signal=event.signalDbm;data.rx_mgmt.link_id=(int)event.link-1;
            }
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,kind,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_EAPOL_TX) {
            struct BSSupplicantTxResult result;
            if(event.length!=sizeof(result) || (event.flags&~1U) || !driver->eapolCount) {bigsurf_fault(driver);return;}
            os_memcpy(&result,event.data,sizeof(result));
            if(result.cookie!=driver->eapol[driver->eapolRead].cookie){bigsurf_fault(driver);return;}
            struct BSSupplicantEapol finished=driver->eapol[driver->eapolRead];
            os_memset(&driver->eapol[driver->eapolRead],0,sizeof(finished));
            driver->eapolRead=(driver->eapolRead+1)%BIGSURF_AUTH_QUEUE;--driver->eapolCount;
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            data.eapol_tx_status.dst=finished.destination;data.eapol_tx_status.data=finished.data;
            data.eapol_tx_status.data_len=finished.length;data.eapol_tx_status.ack=event.flags&1;data.eapol_tx_status.link_id=(int)event.link-1;
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,EVENT_EAPOL_TX_STATUS,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_EAPOL_RX) {
            // An EAPOL frame racing an ended association attempt (e.g. after a
            // rejection) is the peer's, not a kernel protocol violation: drop it
            // as mac80211 does for a non-associated peer. The AP retransmits M1.
            if(!driver->associated) {
                wpa_msg(driver->context,MSG_INFO,"BIGSURF-EAPOL-DROPPED not associated (requested=%d submitted=%d completed=%d)",
                        driver->associationRequested,driver->associationSubmitted,driver->associationCompleted);
                continue;
            }
            if(event.length<12 || event.length>8+BS_SUPPLICANT_MAX_EAPOL ||
               (event.flags&~1U) || event.frequency!=frequency ||
               event.data[6] || event.data[7] || (event.data[0]&1) ||
               12U+WPA_GET_BE16(event.data+10)!=event.length){bigsurf_fault(driver);return;}
            unsigned any=0;for(unsigned i=0;i<6;++i)any|=event.data[i];if(!any){bigsurf_fault(driver);return;}
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            data.eapol_rx.src=driver->mlAuth && !os_memcmp(event.data,peer,6)?
                driver->mlInfo.ap.address:event.data;data.eapol_rx.data=event.data+8;data.eapol_rx.data_len=event.length-8;
            data.eapol_rx.encrypted=event.flags&1?FRAME_ENCRYPTED:FRAME_NOT_ENCRYPTED;data.eapol_rx.link_id=(int)event.link-1;
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,EVENT_EAPOL_RX,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_AUTH_TX) {
            struct BSSupplicantTxResult result;
            if(event.length!=sizeof(result) || (event.flags&~1U) || !driver->authInFlight || !driver->authCount) {
                bigsurf_fault(driver);return;
            }
            os_memcpy(&result,event.data,sizeof(result));
            if(result.cookie!=driver->auth[driver->authRead].cookie){bigsurf_fault(driver);return;}
            // Copy before popping: callback can queue another auth frame or
            // deinitialize this driver, including the queue backing memory.
            struct BSSupplicantAuth finished=driver->auth[driver->authRead];
            os_memset(&driver->auth[driver->authRead],0,sizeof(finished));
            driver->authRead=(driver->authRead+1)%BIGSURF_AUTH_QUEUE;
            --driver->authCount;driver->authInFlight=0;
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            data.tx_status.type=0;data.tx_status.stype=11;data.tx_status.dst=finished.bssid;
            data.tx_status.data=finished.frame;data.tx_status.data_len=finished.length;
            data.tx_status.ack=event.flags&1;data.tx_status.link_id=(int)event.link-1;
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,EVENT_TX_STATUS,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_ASSOC_REQUEST_IES) {
            if(!driver->associationSubmitted || driver->associationRequestReceived || event.frequency!=driver->authFrequency ||
               event.length>sizeof(driver->associationRequestIEs)){bigsurf_fault(driver);return;}
            for(size_t pos=0;pos<event.length;) {
                if(event.length-pos<2 || event.data[pos+1]>event.length-pos-2){bigsurf_fault(driver);return;}
                pos+=2+event.data[pos+1];
            }
            os_memcpy(driver->associationRequestIEs,event.data,event.length);
            driver->associationRequestIELength=event.length;driver->associationRequestReceived=1;continue;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_ASSOC_TX) {
            struct BSSupplicantTxResult result;
            if(!driver->associationSubmitted || driver->associationTxDone || event.length!=sizeof(result) || (event.flags&~1U)) {
                bigsurf_fault(driver);return;
            }
            os_memcpy(&result,event.data,sizeof(result));
            if(result.cookie!=driver->association.cookie){bigsurf_fault(driver);return;}
            driver->associationTxDone=1;driver->associationTxAck=event.flags&1;
            // ACK alone is not association. A response may precede this event.
            if(driver->associationRejected)bigsurf_end_association_attempt(driver);
            continue;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_ASSOC_FRAME && driver->associationSubmitted && !driver->associationCompleted) {
            const u8 *p=event.data;
            const int reassociation=driver->association.flags&BS_SUPPLICANT_ASSOC_REASSOCIATE;
            if(event.length<30 || p[0]!=(reassociation?0x30:0x10) || (p[1]&~8U) || event.frequency!=driver->authFrequency ||
               os_memcmp(p+4,driver->transport.identity.address,ETH_ALEN) || os_memcmp(p+10,driver->authPeer,ETH_ALEN) ||
               os_memcmp(p+16,driver->authPeer,ETH_ALEN))continue;
            if(!driver->associationRequestReceived){bigsurf_fault(driver);return;}
            u8 requestIEs[BS_SUPPLICANT_MAX_FRAME];
            const size_t requestIELength=driver->associationRequestIELength;
            os_memcpy(requestIEs,driver->associationRequestIEs,requestIELength);
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            const unsigned status=WPA_GET_LE16(p+26);driver->associationCompleted=1;
            if(status) {
                data.assoc_reject.bssid=p+16;data.assoc_reject.status_code=status;
                data.assoc_reject.resp_ies=p+30;data.assoc_reject.resp_ies_len=event.length-30;
            } else {
                data.assoc_info.freq=event.frequency;data.assoc_info.reassoc=reassociation;
                data.assoc_info.req_ies=requestIEs;data.assoc_info.req_ies_len=requestIELength;
                data.assoc_info.resp_ies=p+30;data.assoc_info.resp_ies_len=event.length-30;
                data.assoc_info.resp_frame=p;data.assoc_info.resp_frame_len=event.length;
                data.assoc_info.assoc_link_id=-1;
                if(driver->mlAuth) {
                    const struct BSMlQuery query={driver->association.lease,driver->association.cookie};
                    struct BSMlAssociationInfo *info=&driver->mlInfo;
                    if(BSDriverMlInfo(&driver->transport,&query,info)!=kIOReturnSuccess ||
                       info->ap.id!=driver->mlSetup.ap.id || os_memcmp(info->ap.address,driver->mlSetup.ap.address,6) ||
                       os_memcmp(info->localMld,driver->transport.identity.address,6) ||
                       info->requested!=driver->mlSetup.requested || (info->accepted&~info->requested) ||
                       !(info->accepted&BIT(info->ap.id)) || info->aid!=(WPA_GET_LE16(p+28)&0x3fff)) {
                        bigsurf_fault(driver);return;
                    }
                    data.assoc_info.assoc_link_id=info->ap.id;
                }
                driver->associated=1;
            }
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,status?EVENT_ASSOC_REJECT:EVENT_ASSOC,&data);
            // After upstream consumed the event (its data points into this frame).
            if(status) {
                if(driver->associationTxDone)bigsurf_end_association_attempt(driver);
                else driver->associationRejected=1;
            }
            return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_AUTH_FRAME && driver->authenticating && !driver->associationRequested) {
            const u8 *p=event.data;
            if(event.length<30 || event.frequency!=driver->authFrequency || p[0]!=0xb0 || (p[1]&~8U) ||
               os_memcmp(p+4,driver->transport.identity.address,ETH_ALEN) ||
               os_memcmp(p+10,driver->authPeer,ETH_ALEN) || os_memcmp(p+16,driver->authPeer,ETH_ALEN) ||
               WPA_GET_LE16(p+24)!=driver->authAlgorithm)continue;
            union wpa_event_data data;os_memset(&data,0,sizeof(data));
            os_memcpy(data.auth.peer,p+10,ETH_ALEN);os_memcpy(data.auth.bssid,p+16,ETH_ALEN);
            data.auth.auth_type=WPA_GET_LE16(p+24);data.auth.auth_transaction=WPA_GET_LE16(p+26);
            data.auth.status_code=WPA_GET_LE16(p+28);data.auth.ies=p+30;data.auth.ies_len=event.length-30;
            data.auth.frame_body=p+24;data.auth.frame_body_len=event.length-24;
            // SAE's scalar, element and confirm offsets are known to the SME,
            // which validates the peer MLD after parsing the SAE exchange.
            if(driver->mlAuth && data.auth.auth_type==0 && !data.auth.status_code &&
               bigsurf_auth_mle(data.auth.ies,data.auth.ies_len,driver->mlSetup.ap.address)!=1)continue;
            driver->authCompleted=data.auth.status_code==0 && data.auth.auth_transaction==2;
            // Before the event: upstream may answer it with a new authentication
            // (e.g. the next SAE group after status 77), which the reset must not end.
            if(bigsurf_auth_refused(data.auth.auth_type,data.auth.auth_transaction,data.auth.status_code))
                bigsurf_end_refused_auth(driver);
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            wpa_supplicant_event(driver->context,EVENT_AUTH,&data);return;
        }
        if(event.kind==BS_SUPPLICANT_EVENT_SCAN_FRAME && driver->scanning)bigsurf_observe(driver,&event);
        if(event.kind==BS_SUPPLICANT_EVENT_SCAN_DONE && driver->scanning) {
            eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
            if(!event.flags && bigsurf_probe_missing(driver))return;
            bigsurf_complete(driver,event.flags!=0);return;
        }
    }
    eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);
}
static void *bigsurf_init(void *context,const char *ifname) {
    struct bigsurf_driver *driver=os_zalloc(sizeof(*driver));if(!driver)return NULL;
    driver->context=context;
    if(BSDriverOpen(&driver->transport)!=kIOReturnSuccess ||
       os_strcmp(ifname,driver->transport.identity.interfaceName) ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_SCAN) ||
       BSDriverBind(&driver->transport)!=kIOReturnSuccess) {
        BSDriverClose(&driver->transport);os_free(driver);return NULL;
    }
    if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER) {
        // Owner OFF intent survives service restarts. Binding confirmed a stop,
        // so the only valid observations are stopped OFF or stopped ON.
        struct BSSupplicantRadioStatus radio;
        if(BSDriverRadioStatus(&driver->transport,&radio)!=kIOReturnSuccess || !radio.bound || radio.firmwareRunning ||
           radio.generation!=driver->transport.status.generation ||
           radio.state!=(radio.intent==BS_SUPPLICANT_RADIO_INTENT_OFF?BS_SUPPLICANT_RADIO_STATE_OFF:BS_SUPPLICANT_RADIO_STATE_ON)) {
            BSDriverClose(&driver->transport);os_free(driver);return NULL;
        }
        if(radio.intent==BS_SUPPLICANT_RADIO_INTENT_OFF)driver->radioStage=1;
    }
    eloop_register_timeout(0,20000,bigsurf_poll,driver,NULL);return driver;
}
static void bigsurf_deinit(void *private) {
    struct bigsurf_driver *driver=private;
    eloop_cancel_timeout(bigsurf_poll,driver,NULL);eloop_cancel_timeout(bigsurf_signal_tick,driver,NULL);
    BSDriverClose(&driver->transport);bigsurf_clear(driver);os_free(driver);
}
static int bigsurf_scan(void *private,struct wpa_driver_scan_params *params) {
    struct bigsurf_driver *driver=private;
    // Refused during authentication/association only. An associated station
    // keeps authenticating set for its peer; mac80211 scans it as connected.
    if(driver->failed || driver->recoveryStage || driver->radioStage || driver->remoteDisconnect || driver->scanning || driver->disconnectScan ||
       (driver->authenticating && !driver->associated) || !params || params->p2p_probe)return -1;
    if(params->num_ssids>WPAS_MAX_SCAN_SSIDS || params->num_ssids>BS_SUPPLICANT_MAX_SCAN_SSIDS || params->mac_addr_rand ||
       params->mac_addr || params->mac_addr_mask || params->duration_mandatory ||
       params->sched_scan_plans_num)return -1;
    struct BSSupplicantScan request;os_memset(&request,0,sizeof(request));
    request.lease=(struct BSSupplicantRequest){BS_SUPPLICANT_ABI_VERSION,sizeof(request.lease),driver->transport.status.generation};
    for(size_t i=0;i<params->num_ssids;++i) {
        const size_t length=params->ssids[i].ssid_len;
        if(length>32 || (length && !params->ssids[i].ssid))return -1;
        unsigned j;for(j=0;j<request.ssidCount;++j)
            if(request.ssids[j].length==length && (!length || !os_memcmp(request.ssids[j].data,params->ssids[i].ssid,length)))break;
        if(j<request.ssidCount)continue;
        request.ssids[j].length=length;if(length)os_memcpy(request.ssids[j].data,params->ssids[i].ssid,length);++request.ssidCount;
    }
    if(params->freqs) {
        size_t i;for(i=0;i<BS_SUPPLICANT_MAX_SCAN_FREQUENCIES && params->freqs[i];++i) {
            const int f=params->freqs[i];
            if(!(f==2484 || (f>=2412 && f<=2472 && !((f-2412)%5)) || (f>=5180 && f<=5905 && !(f%5)) ||
                 (f>=5955 && f<=7115 && (f-5950)%20==5)))return -1;
            unsigned j;for(j=0;j<request.frequencyCount;++j)if(request.frequencies[j]==(unsigned)f)break;
            if(j==request.frequencyCount)request.frequencies[request.frequencyCount++]=f;
        }
        if(i==BS_SUPPLICANT_MAX_SCAN_FREQUENCIES && params->freqs[i])return -1;
    }
    const uint64_t generation=driver->transport.status.generation;
    IOReturn result;
    if(params->extra_ies_len) {
        struct BSSupplicantMlProbe directed={0};
        if(!(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_DISCOVERY) ||
           !params->extra_ies || !params->bssid || params->extra_ies_len>sizeof(directed.target.ie) ||
           request.ssidCount!=1 || request.frequencyCount!=1)return -1;
        directed.scan=request;os_memcpy(directed.target.bssid,params->bssid,ETH_ALEN);
        directed.target.length=params->extra_ies_len;
        os_memcpy(directed.target.ie,params->extra_ies,params->extra_ies_len);
        result=BSDriverMlProbe(&driver->transport,&directed);
    } else if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST)
        result=BSDriverScanRequest(&driver->transport,&request);
    else {
        if(request.frequencyCount)return -1;
        for(unsigned i=0;i<request.ssidCount;++i)if(request.ssids[i].length)return -1;
        result=BSDriverScan(&driver->transport);
    }
    if(result!=kIOReturnSuccess) {
        if(!bigsurf_epoch_transition(driver,generation) && driver->transport.status.generation!=generation) {
            bigsurf_note_failure(driver,BIGSURF_FAILURE_SUBMISSION,0);
            driver->failed=driver->faultPending=1;BSDriverClose(&driver->transport);
        }
        return -1;
    }
    driver->scanName.length=0;
    if(params->bssid && !is_multicast_ether_addr(params->bssid) && request.ssidCount==1 && request.ssids[0].length) {
        os_memcpy(driver->scanNamedBssid,params->bssid,ETH_ALEN);
        driver->scanName=request.ssids[0];
    }
    ++driver->scanGeneration;
    driver->activeDiscovery=request.ssidCount && !params->extra_ies_len &&
        (driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_DISCOVERY);
    bigsurf_clear_scan(driver);
    if(driver->count)driver->bss[0].mlAttempted=0;
    driver->scanning=1;os_get_reltime(&driver->scanStarted);return 0;
}
static struct wpa_scan_results *bigsurf_results(void *private) {
    struct bigsurf_driver *driver=private;
    struct wpa_scan_results *results=os_zalloc(sizeof(*results));if(!results)return NULL;
    results->res=os_calloc(driver->count?driver->count:1,sizeof(*results->res));
    if(!results->res){os_free(results);return NULL;}
    os_get_reltime(&results->fetch_time);
    for(size_t i=0;i<driver->count;++i) {
        const struct wpa_scan_res *source=driver->bss[i].result;
        size_t bytes=sizeof(*source)+source->ie_len+source->beacon_ie_len;
        struct wpa_scan_res *copy=os_malloc(bytes);
        if(!copy){for(size_t j=0;j<results->num;++j)os_free(results->res[j]);os_free(results->res);os_free(results);return NULL;}
        os_memcpy(copy,source,bytes);
        struct os_reltime age;os_reltime_sub(&results->fetch_time,&driver->bss[i].seen,&age);
        const u64 milliseconds=age.sec>=0?(u64)age.sec*1000+(u64)age.usec/1000:0;
        copy->age=milliseconds>UINT32_MAX?UINT32_MAX:(unsigned int)milliseconds;
        results->res[results->num++]=copy;
    }
    return results;
}
static int bigsurf_capabilities(void *private,struct wpa_driver_capa *capabilities) {
    struct bigsurf_driver *driver=private;os_memset(capabilities,0,sizeof(*capabilities));
    if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_BSS_SELECTION) {
        // iwl_mld's station ext_capa_base advertises Multiple BSSID (bit 22).
        // hostap includes the masked bits in its association request.
        static const u8 extended[]={0,0,BIT(WLAN_EXT_CAPAB_MULTIPLE_BSSID%8)};
        capabilities->extended_capa=capabilities->extended_capa_mask=extended;
        capabilities->extended_capa_len=sizeof(extended);
    }
    capabilities->max_scan_ssids=(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST)?BS_SUPPLICANT_MAX_SCAN_SSIDS:1;
    if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_EAPOL) {
        capabilities->flags|=WPA_DRIVER_FLAGS_CONTROL_PORT;
        capabilities->flags2|=WPA_DRIVER_FLAGS2_CONTROL_PORT_RX|WPA_DRIVER_FLAGS2_CONTROL_PORT_TX_STATUS;
    }
    // Userspace owns Open System authentication and the RSN handshake. Do not
    // offer a secure profile if any required private transport operation is
    // absent (in particular, key ACKs and controlled-port ownership).
    const unsigned required=BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_AUTH_FRAMES|
        BS_SUPPLICANT_CAP_ASSOCIATION|BS_SUPPLICANT_CAP_EAPOL|BS_SUPPLICANT_CAP_CCMP_KEYS|
        BS_SUPPLICANT_CAP_PORT|BS_SUPPLICANT_CAP_DEAUTHENTICATE;
    if((driver->transport.status.capabilities&required)==required) {
        if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_ASSOC)capabilities->flags2|=WPA_DRIVER_FLAGS2_MLO;
        if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ML_KEYS)capabilities->flags2|=WPA_DRIVER_FLAGS2_BEACON_PROTECTION_CLIENT;
        capabilities->key_mgmt=WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK|WPA_DRIVER_CAPA_KEY_MGMT_WPA2;
        capabilities->enc=WPA_DRIVER_CAPA_ENC_CCMP;
        capabilities->auth=WPA_DRIVER_AUTH_OPEN;
        capabilities->flags|=WPA_DRIVER_FLAGS_SME;
        if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF) {
            capabilities->enc|=WPA_DRIVER_CAPA_ENC_BIP;
            capabilities->key_mgmt|=WPA_DRIVER_CAPA_KEY_MGMT_SAE|WPA_DRIVER_CAPA_KEY_MGMT_802_1X_SHA256;
            capabilities->flags|=WPA_DRIVER_FLAGS_SAE;
        }
        // 802.11r over the air: FT-PSK and FT-802.1X, FT-SAE with PMF.
        if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_FAST_TRANSITION) {
            capabilities->key_mgmt|=WPA_DRIVER_CAPA_KEY_MGMT_FT|WPA_DRIVER_CAPA_KEY_MGMT_FT_PSK;
            if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_PMF)capabilities->key_mgmt|=WPA_DRIVER_CAPA_KEY_MGMT_FT_SAE;
        }
        // RM Enabled Capabilities in the association (sme_auth_handle_rrm).
        if(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ACTION_FRAMES)
            capabilities->rrm_flags|=WPA_DRIVER_FLAGS_SUPPORT_RRM;
    }
    return 0;
}
/* mac80211's software CQM (ieee80211_handle_beacon_sig) over the kernel's
 * beacon signal average, read once a second while a threshold is set. */
static void bigsurf_signal_tick(void *eloop_context,void *timeout_context) {
    (void)timeout_context;struct bigsurf_driver *driver=eloop_context;
    if(driver->failed || !driver->signalThreshold)return;
    eloop_register_timeout(1,0,bigsurf_signal_tick,driver,NULL);
    struct BSSupplicantLink link;
    if(!driver->associated || driver->recoveryStage || driver->radioStage ||
       BSDriverLink(&driver->transport,&link)!=kIOReturnSuccess || !link.associated || !link.signalDbm ||
       os_memcmp(link.bssid,driver->authPeer,ETH_ALEN) || link.frequency!=driver->authFrequency)return;
    const int signal=link.signalDbm,threshold=driver->signalThreshold,hysteresis=driver->signalHysteresis,last=driver->lastSignalEvent;
    int above;
    if(signal<threshold && (!last || signal<last-hysteresis))above=0;
    else if(signal>threshold && (!last || signal>last+hysteresis))above=1;
    else return;
    driver->lastSignalEvent=signal;
    union wpa_event_data data;os_memset(&data,0,sizeof(data));
    data.signal_change.frequency=link.frequency;data.signal_change.above_threshold=above;
    data.signal_change.data.signal=signal;data.signal_change.current_noise=WPA_INVALID_NOISE;
    wpa_supplicant_event(driver->context,EVENT_SIGNAL_CHANGE,&data);
}
static int bigsurf_signal_monitor(void *private,int threshold,int hysteresis) {
    struct bigsurf_driver *driver=private;
    if(driver->failed || threshold>0 || threshold<-127 || hysteresis<0 ||
       !(driver->transport.status.capabilities&BS_SUPPLICANT_CAP_ROAM))return -1;
    eloop_cancel_timeout(bigsurf_signal_tick,driver,NULL);
    driver->signalThreshold=threshold;driver->signalHysteresis=hysteresis;driver->lastSignalEvent=0;
    if(threshold)eloop_register_timeout(1,0,bigsurf_signal_tick,driver,NULL);
    return 0;
}
static int bigsurf_signal_poll(void *private,struct wpa_signal_info *info) {
    struct bigsurf_driver *driver=private;
    if(!info)return -1;
    os_memset(info,0,sizeof(*info));
    struct BSSupplicantLink link;
    if(driver->failed || !driver->associated || BSDriverLink(&driver->transport,&link)!=kIOReturnSuccess ||
       !link.associated || os_memcmp(link.bssid,driver->authPeer,ETH_ALEN) || link.frequency!=driver->authFrequency)return -1;
    info->frequency=link.frequency;info->data.signal=link.signalDbm?link.signalDbm:-WPA_INVALID_NOISE;
    info->data.avg_beacon_signal=(s8)link.signalDbm;
    info->current_noise=WPA_INVALID_NOISE;info->chanwidth=CHAN_WIDTH_20;
    return 0;
}
static const u8 *bigsurf_address(void *private) {return ((struct bigsurf_driver *)private)->transport.identity.address;}
static const char *bigsurf_ifname(void *private) {return ((struct bigsurf_driver *)private)->transport.identity.interfaceName;}
static int bigsurf_bssid(void *private,u8 *bssid) {
    struct bigsurf_driver *driver=private;if(driver->failed || !driver->associated || !bssid)return -1;
    const u8 *current=driver->mlAuth?driver->mlInfo.links[driver->mlInfo.ap.id].bssid:driver->authPeer;
    os_memcpy(bssid,current,ETH_ALEN);return 0;
}
// Hostap queries synchronously inside EVENT_ASSOC, including rejected links
// when preparing the requested link KDEs. A legacy association has empty maps.
static int bigsurf_mlo_info(void *private,struct driver_sta_mlo_info *out) {
    struct bigsurf_driver *driver=private;
    os_memset(out,0,sizeof(*out));
    if(!driver->associated || !driver->mlAuth)return 0;
    const struct BSMlAssociationInfo *info=&driver->mlInfo;
    out->req_links=driver->mlReconfigured?info->accepted:info->requested;out->valid_links=info->accepted;out->assoc_link_id=info->ap.id;
    out->default_map=info->defaultMap;os_memcpy(out->ap_mld_addr,info->ap.address,6);
    for(unsigned id=0;id<BS_ML_LINKS;++id)if(info->requested&BIT(id)) {
        os_memcpy(out->links[id].addr,info->links[id].local,6);
        os_memcpy(out->links[id].bssid,info->links[id].bssid,6);
        out->links[id].freq=info->links[id].frequency;
        if(info->tidLinks&BIT(id))out->links[id].t2lmap.uplink=out->links[id].t2lmap.downlink=0xff;
    }
    return 0;
}
// The controlled setup restores one of the two previously accepted links.
static int bigsurf_setup_link_reconfig(void *private,struct wpa_mlo_reconfig_info *info) {
    struct bigsurf_driver *driver=private;
    if(!driver->associated || !driver->mlAuth || !info || info->delete_links || !info->add_links ||
       (info->add_links&(info->add_links-1)) || (info->add_links&~driver->mlInfo.requested) ||
       (info->add_links&driver->mlInfo.accepted))return -1;
    const unsigned id=__builtin_ctz((unsigned)info->add_links);
    struct BSMlRestore request={0};
    request.query=driver->mlInfo.query;request.linkId=id;request.frequency=info->add_link_freq[id];
    os_memcpy(request.bssid,info->add_link_bssid[id],ETH_ALEN);
    return BSDriverMlRestore(&driver->transport,&request)==kIOReturnSuccess?0:-1;
}
static int bigsurf_ssid(void *private,u8 *ssid) {
    struct bigsurf_driver *driver=private;if(driver->failed || !driver->associated || !ssid)return -1;
    os_memcpy(ssid,driver->association.ssid,driver->association.ssidLength);return driver->association.ssidLength;
}
const struct wpa_driver_ops wpa_driver_bigsurf_ops={
    .name="bigsurf",.desc="BigSurf BE201 private MLD transport",
    .init=bigsurf_init,.deinit=bigsurf_deinit,.scan2=bigsurf_scan,
    .get_scan_results2=bigsurf_results,.get_capa=bigsurf_capabilities,
    .get_hw_feature_data=bigsurf_hw_features,
    .authenticate=bigsurf_authenticate,.associate=bigsurf_associate,.get_bssid=bigsurf_bssid,.get_sta_mlo_info=bigsurf_mlo_info,.setup_link_reconfig=bigsurf_setup_link_reconfig,.get_ssid=bigsurf_ssid,
    .tx_control_port=bigsurf_eapol,
    .set_key=bigsurf_key,.set_supp_port=bigsurf_port,.set_operstate=bigsurf_operstate,
    .deauthenticate=bigsurf_deauthenticate,
    .send_action=bigsurf_action,
    .signal_monitor=bigsurf_signal_monitor,.signal_poll=bigsurf_signal_poll,
    .radio_disable=bigsurf_radio_disable,
    .get_mac_addr=bigsurf_address,.get_ifname=bigsurf_ifname
};
