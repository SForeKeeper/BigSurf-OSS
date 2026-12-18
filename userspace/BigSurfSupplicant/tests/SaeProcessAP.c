/* SPDX-License-Identifier: BSD-3-Clause */
/* Offline AP-side SAE peer. Uses the separately verified upstream crypto;
 * neither endpoint receives a precomputed PMK from the test harness. */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/wpabuf.h"
#include "common/sae.h"
#include "common/wpa_common.h"
#include "Wpa2TestBridge.h"

static const u8 station[]={2,3,4,5,6,7},ap[]={2,20,21,22,23,24};
static struct sae_data sae;
static u8 cached_pmk[32],cached_pmkid[16];
static int cached,authenticated,open_auth,challenged;
static const u8 challenge[32]={0x42,0x19,0x72,0x81,3,5,7,11,13,17,19,23,29,31,37,41,
    43,47,53,59,61,67,71,73,79,83,89,97,101,103,107,109};
static void require(int ok,const char *what) {
    if(!ok){fprintf(stderr,"TEST_AP_FAILURE SAE %s\n",what);exit(90);}
}
int TestApAuthenticate(const u8 *frame,size_t length) {
    require(length>=30 && frame[0]==0xb0 && !os_memcmp(frame+4,ap,6) && !os_memcmp(frame+10,station,6),"auth framing");
    const unsigned algorithm=WPA_GET_LE16(frame+24),transaction=WPA_GET_LE16(frame+26),status=WPA_GET_LE16(frame+28);
    if(algorithm==0) {
        require(cached && transaction==1 && !status,"Open System requires AP PMKSA cache");open_auth=1;
        const u8 response[]={0,0,2,0,0,0};return TestKernelAuthentication(response,sizeof(response));
    }
    require(algorithm==3,"selected SAE algorithm");
    struct wpabuf *reply=wpabuf_alloc(2048);require(reply!=NULL,"response allocation");
    wpabuf_put_le16(reply,3);wpabuf_put_le16(reply,transaction);wpabuf_put_le16(reply,status);
    if(transaction==1) {
        if(!challenged) {
            challenged=1;WPA_PUT_LE16((u8 *)wpabuf_mhead(reply)+4,76);wpabuf_put_le16(reply,BIGSURF_SAE_GROUP);
#ifdef BIGSURF_SAE_H2E_TEST
            wpabuf_put_u8(reply,255);wpabuf_put_u8(reply,1+sizeof(challenge));wpabuf_put_u8(reply,93);
#endif
            wpabuf_put_data(reply,challenge,sizeof(challenge));
            const int result=TestKernelAuthentication(wpabuf_head(reply),wpabuf_len(reply));wpabuf_free(reply);return result;
        }
        sae_clear_data(&sae);authenticated=open_auth=0;
        int groups[]={BIGSURF_SAE_GROUP,0};
        require(sae_set_group(&sae,BIGSURF_SAE_GROUP)==0,"set negotiated ECC group");sae.akmp=WPA_KEY_MGMT_SAE;
#ifdef BIGSURF_SAE_H2E_TEST
        require(status==126,"H2E status preserved by production backend");
        struct sae_pt *pt=sae_derive_pt(groups,(const u8 *)"lab",3,(const u8 *)"test-passphrase",15,NULL,0);
        require(pt && sae_prepare_commit_pt(&sae,pt,ap,station,NULL,NULL)==0,"derive password element through H2E");
        sae_deinit_pt(pt);
#else
        require(status==0,"hunting-and-pecking status preserved");
        require(sae_prepare_commit(ap,station,(const u8 *)"test-passphrase",15,&sae)==0,"derive password element");
#endif
        const u8 *token=NULL;size_t token_length=0;
        require(sae_parse_commit(&sae,frame+30,length-30,&token,&token_length,groups,status==126,NULL)==0 &&
                sae_process_commit(&sae)==0,"parse station commit and derive SAE key");
        require(token && token_length==sizeof(challenge) && !os_memcmp(token,challenge,sizeof(challenge)),"anti-clogging token echoed exactly");
        fprintf(stderr,"TEST_AP_SAE_TOKEN\n");
        require(sae_write_commit(&sae,reply,NULL,NULL,0)==0,"encode AP commit");sae.state=SAE_COMMITTED;
    } else {
        require(transaction==2 && !status && sae.state==SAE_COMMITTED,"confirm follows commit");
        if(sae_check_confirm(&sae,frame+30,length-30,NULL)!=0) {
            require(!TestKernelAuthorized() && !TestKernelData(),"wrong password remains unauthorized");
            fprintf(stderr,"TEST_AP_BAD_PASSWORD\n");wpabuf_free(reply);return 1;
        }
        require(sae_write_confirm(&sae,reply)==0 && sae.pmk_len==32,"encode AP confirm");
#ifdef BIGSURF_SAE_BAD_CONFIRM_TEST
        ((u8 *)wpabuf_mhead(reply))[8]^=1;
        fprintf(stderr,"TEST_AP_SAE_BAD_CONFIRM\n");
#else
        os_memcpy(cached_pmk,sae.pmk,32);os_memcpy(cached_pmkid,sae.pmkid,16);
        cached=authenticated=1;sae.state=SAE_ACCEPTED;
        fprintf(stderr,"TEST_AP_SAE_CONFIRMED h2e=%d\n",sae.h2e);
#endif
    }
    const int result=TestKernelAuthentication(wpabuf_head(reply),wpabuf_len(reply));wpabuf_free(reply);return result;
}
int TestApSaePmk(u8 *pmk,const u8 *ies,size_t length) {
    require(cached && (authenticated || open_auth),"association requires completed SAE or cached PMKSA");
    int found=0;
    for(size_t pos=0;pos<length;) {
        require(length-pos>=2 && ies[pos+1]<=length-pos-2,"association IE bounds");
        const size_t size=2+ies[pos+1];
        if(ies[pos]==48) {
            struct wpa_ie_data data;
            require(wpa_parse_wpa_ie_rsn(ies+pos,size,&data)==0 && data.key_mgmt==WPA_KEY_MGMT_SAE &&
                    (data.capabilities&0x80),"SAE association selects protected RSN profile");
            if(open_auth)require(data.num_pmkid==1 && !os_memcmp(data.pmkid,cached_pmkid,16),"cached association names matching AP PMKID");
            found=1;
        }
        pos+=size;
    }
    require(found,"association has RSN IE");os_memcpy(pmk,cached_pmk,32);
    if(open_auth)fprintf(stderr,"TEST_AP_SAE_PMKSA\n");return 1;
}
void TestApSaeStop(void) {
    // AP PMKSA cache intentionally survives a station disconnect; exchange
    // scalars and confirmation state do not. It is test-process-local only.
    sae_clear_data(&sae);authenticated=open_auth=challenged=0;
}
