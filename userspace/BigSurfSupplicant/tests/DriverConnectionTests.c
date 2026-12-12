/* SPDX-License-Identifier: BSD-3-Clause */
/* Production userspace client, with only the IOKit boundary replaced. */
#include "DriverConnection.h"
#include "ScanDisplay.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks,closed,mutations,reads;
static uint64_t generation=1,sequence=1;
static int malformed,stale;
static unsigned radio_mutations,radio_reads;
static unsigned channel_malformed;
static int radio_malformed; /* 0 valid OFF; 1 size; 2 state; 3 OFF+running; 4 failure+ON; 5 intent; 6 UNKNOWN state */
static uint32_t radio_capability=BS_SUPPLICANT_CAP_RADIO_POWER;
static void check(int ok,const char *label){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",label);exit(1);}}
CFMutableDictionaryRef IOServiceMatching(const char *name){check(!strcmp(name,"BigSurfWiFi"),"match real class");return NULL;}
io_service_t IOServiceGetMatchingService(mach_port_t port,CFDictionaryRef dict){(void)port;(void)dict;return 1;}
kern_return_t IOServiceOpen(io_service_t service,task_port_t task,uint32_t type,io_connect_t *out){
    (void)service;(void)task;check(type==BS_SUPPLICANT_CLIENT_TYPE,"privileged client type");*out=2;return KERN_SUCCESS;
}
kern_return_t IOObjectRelease(io_object_t object){(void)object;return KERN_SUCCESS;}
kern_return_t IOServiceClose(io_connect_t object){(void)object;++closed;return KERN_SUCCESS;}
kern_return_t IOConnectCallStructMethod(mach_port_t port,uint32_t selector,const void *input,size_t inputSize,void *output,size_t *size){
    check(port==2,"owned connection");
    if(selector==BS_SUPPLICANT_IDENTITY){
        struct BSSupplicantIdentity identity={1,sizeof(identity),{2,3,4,5,6,7},{0,0},"en7"};
        check(inputSize==0 && *size==sizeof(identity),"identity ABI");
        memcpy(output,&identity,sizeof(identity));*size=sizeof(identity);return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_STATUS){
        check(inputSize==0 && *size==sizeof(struct BSSupplicantStatus),"status ABI");
        struct BSSupplicantStatus status={1,sizeof(status),generation,BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_SCAN_REQUEST|radio_capability,1,0,0};
        memcpy(output,&status,sizeof(status));*size=sizeof(status);return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_CHANNELS) {
        check(!input && !inputSize && *size==sizeof(struct BSSupplicantChannels),"channel observation needs no lease or binding");
        if(channel_malformed==7)return kIOReturnUnsupported;
        struct BSSupplicantChannels channels={0};channels.version=1;channels.size=sizeof(channels);channels.count=1;
        channels.channels[0]=(struct BSSupplicantChannel){5280,56,BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR};
        channels.rateCount5G=1;channels.rates5G[0]=60;
        if(channel_malformed==1)channels.size=0;
        if(channel_malformed==2)channels.count=BS_SUPPLICANT_MAX_CHANNELS+1;
        if(channel_malformed==3)channels.rateCount5G=BS_SUPPLICANT_MAX_RATES+1;
        if(channel_malformed==4)channels.channels[0].frequency=5300;
        if(channel_malformed==5)channels.channels[0].flags=8;
        memcpy(output,&channels,sizeof(channels));*size=sizeof(channels)-(channel_malformed==6);return 0;
    }
    if(selector==BS_SUPPLICANT_RADIO_STATUS) {
        check(!input && inputSize==0 && *size==sizeof(struct BSSupplicantRadioStatus),"radio status is a lease-free observation");
        ++radio_reads;
        struct BSSupplicantRadioStatus status={1,sizeof(status),generation,BS_SUPPLICANT_RADIO_INTENT_OFF,BS_SUPPLICANT_RADIO_STATE_OFF,
            BS_SUPPLICANT_RFKILL_UNKNOWN,0,0,0};
        if(radio_malformed==1)status.size=36;
        if(radio_malformed==2)status.state=5;
        if(radio_malformed==3)status.firmwareRunning=1;
        if(radio_malformed==4){status.state=BS_SUPPLICANT_RADIO_STATE_ON;status.intent=1;status.failure=8;}
        if(radio_malformed==5)status.intent=2;
        if(radio_malformed==6)status.state=BS_SUPPLICANT_RADIO_STATE_UNKNOWN;
        memcpy(output,&status,sizeof(status));*size=sizeof(status);return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_RADIO) {
        const struct BSSupplicantRadio *radio=input;
        check(inputSize==sizeof(*radio) && !output && !size,"exact radio IPC shape");
        check(radio->lease.generation==generation && radio->intent<=1 && !radio->reserved,"radio intent bound to current lease");
        ++mutations;++radio_mutations;if(radio->intent==BS_SUPPLICANT_RADIO_INTENT_OFF)++generation;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_SCAN_REQUEST) {
        const struct BSSupplicantScan *scan=input;
        check(inputSize==sizeof(*scan) && !output && !size,"typed scan exact IPC shape");
        check(scan->lease.generation==generation && scan->ssidCount==1 && scan->ssids[0].length==3 &&
              !memcmp(scan->ssids[0].data,"lab",3) && scan->frequencies[0]==5180,"scan preserves SSID/channel and generation");
        ++mutations;return 0;
    }
    if(selector==BS_SUPPLICANT_DEAUTHENTICATE) {
        const struct BSSupplicantDeauthenticate *deauth=input;
        check(inputSize==sizeof(*deauth) && !output && !size && deauth->reason==3,"typed deauthentication request");
        check(deauth->lease.generation==generation,"deauthentication belongs to original generation");
        ++mutations;++generation;return 0;
    }
    if(selector==BS_SUPPLICANT_MANAGEMENT) {
        const struct BSSupplicantManagement *management=input;
        check(inputSize==sizeof(*management) && !output && !size,"exact management IPC shape");
        check(management->lease.generation==generation && management->cookie==45 && management->length==28 &&
              management->frequency==5180,"management generation/cookie/channel retained");
        ++mutations;return 0;
    }
    if(selector==BS_SUPPLICANT_ML_KEY) {
        const struct BSMlKey *request=input;
        check(inputSize==sizeof(*request) && !output && !size && request->cookie==42 && request->linkId==0 &&
              request->key.group && request->key.index==6 && request->key.material[0]==42 &&
              request->key.lease.generation==generation,"BIGTK for IEEE link zero reaches the scoped selector");
        ++mutations;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_KEY) {
        const struct BSSupplicantKey *key=input;
        check(inputSize==sizeof(*key) && !output && !size,"exact key IPC shape");
        check(key->lease.generation==generation && key->receivePn==0x060504030201ULL && key->material[0]==42,"key RSC and material retained");
        ++mutations;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_PORT) {
        const struct BSSupplicantPort *portRequest=input;
        check(inputSize==sizeof(*portRequest) && !output && !size,"exact port IPC shape");
        check(portRequest->lease.generation==generation && portRequest->authorized==1,"authorization bound to current generation");
        ++mutations;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_EAPOL) {
        const struct BSSupplicantEapol *eapol=input;
        check(inputSize==sizeof(*eapol) && !output && !size,"exact EAPOL IPC shape");
        check(eapol->lease.generation==generation && eapol->cookie==44 && eapol->length==4,"EAPOL generation and cookie retained");
        ++mutations;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_ASSOCIATE) {
        const struct BSSupplicantAssociate *association=input;
        check(inputSize==sizeof(*association) && !output && !size,"exact association IPC shape");
        check(association->lease.generation==generation && association->cookie==43,"association generation and cookie retained");
        ++mutations;return KERN_SUCCESS;
    }
    if(selector==BS_SUPPLICANT_AUTHENTICATE) {
        const struct BSSupplicantAuth *auth=input;
        check(inputSize==sizeof(*auth) && !output && !size,"exact auth IPC shape");
        check(auth->lease.generation==generation && auth->cookie==42 && auth->length==30,"auth generation and cookie preserved");
        ++mutations;return KERN_SUCCESS;
    }
    check(inputSize==sizeof(struct BSSupplicantRequest),"request ABI");
    const struct BSSupplicantRequest *request=input;
    if(stale || request->generation!=generation)return kIOReturnNotPermitted;
    if(selector==BS_SUPPLICANT_READ_EVENT){
        ++reads;struct BSSupplicantEvent *event=output;memset(event,0,sizeof(*event));
        event->version=1;event->generation=generation;event->sequence=sequence;
        event->kind=BS_SUPPLICANT_EVENT_SCAN_DONE;event->length=malformed?4097:0;
        *size=offsetof(struct BSSupplicantEvent,data);return KERN_SUCCESS;
    }
    ++mutations;if(selector==BS_SUPPLICANT_BIND || selector==BS_SUPPLICANT_DISCONNECT)++generation;
    return KERN_SUCCESS;
}
int main(void){
    {
        struct BSSupplicantEvent event={0};const uint8_t *ssid=NULL;size_t length=0;
        event.kind=BS_SUPPLICANT_EVENT_SCAN_FRAME;event.length=41;event.data[0]=0x80;
        event.data[36]=0;event.data[37]=3;memcpy(event.data+38,"a\0b",3);
        check(BSScanSSID(&event,&ssid,&length) && length==3 && !memcmp(ssid,"a\0b",3),"binary beacon SSID preserved");
        event.data[0]=0x50;check(BSScanSSID(&event,&ssid,&length),"probe response SSID");
        event.data[0]=0x08;check(!BSScanSSID(&event,&ssid,&length),"data frame not a scan display");event.data[0]=0x80;
        event.length=40;check(!BSScanSSID(&event,&ssid,&length),"truncated SSID rejected");
        event.length=38;event.data[37]=0;check(BSScanSSID(&event,&ssid,&length) && !length,"hidden SSID retained");
        event.length=39;check(!BSScanSSID(&event,&ssid,&length),"trailing partial IE rejected");
        event.length=40;event.data[38]=0;event.data[39]=0;check(!BSScanSSID(&event,&ssid,&length),"duplicate SSID rejected");
        event.length=71;event.data[37]=33;check(!BSScanSSID(&event,&ssid,&length),"oversized SSID rejected");
        event.length=BS_SUPPLICANT_MAX_FRAME+1;check(!BSScanSSID(&event,&ssid,&length),"oversized frame rejected");
        check(!BSScanSSID(NULL,&ssid,&length),"null frame rejected");
    }
    struct BSDriverConnection driver;struct BSSupplicantEvent event;
    {
        /* A broker observes radio power through an open, never-bound connection. */
        struct BSDriverConnection observer;struct BSSupplicantRadioStatus radio;
        check(BSDriverOpen(&observer)==0 && !mutations,"observer opens without binding");
        struct BSSupplicantChannels channels;
        check(BSDriverChannels(&observer,&channels)==0 && channels.count==1 && channels.channels[0].frequency==5280 &&
              channels.channels[0].flags==(BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR) &&
              channels.rates5G[0]==60 && !mutations,"current firmware channels and rates observed without mutation");
        for(channel_malformed=1;channel_malformed<=6;++channel_malformed)
            check(BSDriverChannels(&observer,&channels)==kIOReturnBadMessageID,"invalid channel observation rejected");
        check(BSDriverChannels(&observer,&channels)==kIOReturnUnsupported,"old kernel reports unsupported; no invented channels");
        channel_malformed=0;
        check(BSDriverRadioStatus(&observer,&radio)==0 && radio.intent==BS_SUPPLICANT_RADIO_INTENT_OFF &&
              radio.state==BS_SUPPLICANT_RADIO_STATE_OFF && radio.hardwareKill==BS_SUPPLICANT_RFKILL_UNKNOWN && !mutations,
              "unbound radio observation without lease or mutation");
        for(radio_malformed=1;radio_malformed<=6;++radio_malformed)
            check(BSDriverRadioStatus(&observer,&radio)==kIOReturnBadMessageID && !radio.state,"inconsistent radio observation rejected");
        radio_malformed=0;
        struct BSSupplicantRadio off={{1,sizeof(off.lease),generation},BS_SUPPLICANT_RADIO_INTENT_OFF,0};
        radio_capability=0;check(BSDriverRefresh(&observer)==0,"refresh old-kernel capabilities");
        const unsigned reads_before=radio_reads;
        check(BSDriverRadioStatus(&observer,&radio)==kIOReturnUnsupported && radio_reads==reads_before &&
              BSDriverRadio(&observer,&off)==kIOReturnUnsupported && !radio_mutations,"old kernel: no radio IPC is attempted");
        radio_capability=BS_SUPPLICANT_CAP_RADIO_POWER;BSDriverClose(&observer);
        check(BSDriverRadioStatus(&observer,&radio)==kIOReturnNotOpen,"closed observer rejected");
        check(closed==1,"observer closed");closed=0;
    }
    check(BSDriverOpen(&driver)==0,"open and query");
    check(!strcmp(driver.identity.interfaceName,"en7") && driver.identity.address[0]==2,"real identity retained");
    check(BSDriverBind(&driver)==0 && driver.status.generation==2,"bind observes new epoch");
    check(BSDriverReadEvent(&driver,&event)==0,"valid event delivered");
    check(BSDriverReadEvent(&driver,&event)==kIOReturnBadMessageID,"duplicate event rejected");
    ++sequence;malformed=1;check(BSDriverReadEvent(&driver,&event)==kIOReturnBadMessageID,"oversized event rejected");malformed=0;
    ++generation;stale=1;const unsigned before=mutations;
    check(BSDriverReadEvent(&driver,&event)==kIOReturnNotPermitted && driver.status.generation==generation,"reset refreshes observation");
    check(mutations==before,"refresh never replays mutation");stale=0;
    check(BSDriverScan(&driver)==0,"current epoch scan");
    struct BSSupplicantScan scan={0};scan.lease=(struct BSSupplicantRequest){1,sizeof(scan.lease),generation};
    scan.ssidCount=scan.frequencyCount=1;scan.ssids[0].length=3;memcpy(scan.ssids[0].data,"lab",3);scan.frequencies[0]=5180;
    check(BSDriverScanRequest(&driver,&scan)==0,"directed scan typed transport");
    const unsigned afterScan=mutations;--scan.lease.generation;
    check(BSDriverScanRequest(&driver,&scan)==kIOReturnNotPermitted && mutations==afterScan,"stale scan not restamped or replayed");
    scan.lease.generation=generation;scan.ssids[0].length=33;
    check(BSDriverScanRequest(&driver,&scan)==kIOReturnBadArgument && mutations==afterScan,"oversized scan SSID rejected before IPC");
    scan.ssids[0].length=3;driver.status.capabilities&=~BS_SUPPLICANT_CAP_SCAN_REQUEST;
    check(BSDriverScanRequest(&driver,&scan)==kIOReturnUnsupported && mutations==afterScan,"new operation gated by capability");
    driver.status.capabilities|=BS_SUPPLICANT_CAP_SCAN_REQUEST;
    check(BSDriverDisconnect(&driver)==0 && driver.status.generation==generation,"disconnect observes reset");
    struct BSSupplicantAuth auth;memset(&auth,0,sizeof(auth));
    auth.lease=(struct BSSupplicantRequest){1,sizeof(auth.lease),generation};auth.cookie=42;
    auth.length=30;auth.ssidLength=3;
    check(BSDriverAuthenticate(&driver,&auth)==0,"typed auth request submitted");
    const unsigned afterAuth=mutations;--auth.lease.generation;
    check(BSDriverAuthenticate(&driver,&auth)==kIOReturnNotPermitted && mutations==afterAuth,"queued stale auth is never restamped into new epoch");
    auth.lease.generation=generation;auth.length=BS_SUPPLICANT_MAX_TX_FRAME+1;
    check(BSDriverAuthenticate(&driver,&auth)==kIOReturnBadArgument && mutations==afterAuth,"oversized management frame not submitted");
    struct BSSupplicantAssociate association;memset(&association,0,sizeof(association));
    association.lease=(struct BSSupplicantRequest){1,sizeof(association.lease),generation};association.cookie=43;
    association.ssidLength=3;association.listenInterval=10;
    check(BSDriverAssociate(&driver,&association)==0,"association submitted through typed transport");
    const unsigned afterAssociation=mutations;--association.lease.generation;
    check(BSDriverAssociate(&driver,&association)==kIOReturnNotPermitted && mutations==afterAssociation,"stale association is not silently restamped");
    association.lease.generation=generation;association.ieLength=BS_SUPPLICANT_MAX_ASSOC_IES+1;
    check(BSDriverAssociate(&driver,&association)==kIOReturnBadArgument && mutations==afterAssociation,"association IE bounds checked before IOKit");
    struct BSSupplicantEapol eapol;memset(&eapol,0,sizeof(eapol));
    eapol.lease=(struct BSSupplicantRequest){1,sizeof(eapol.lease),generation};eapol.cookie=44;eapol.length=4;eapol.noEncrypt=1;
    check(BSDriverEapol(&driver,&eapol)==0,"typed EAPOL submitted");const unsigned afterEapol=mutations;
    --eapol.lease.generation;
    check(BSDriverEapol(&driver,&eapol)==kIOReturnNotPermitted && mutations==afterEapol,"stale EAPOL never restamped");
    eapol.lease.generation=generation;eapol.data[3]=1;
    check(BSDriverEapol(&driver,&eapol)==kIOReturnBadArgument && mutations==afterEapol,"EAPOL length mismatch refused before IPC");
    eapol.data[3]=0;eapol.length=BS_SUPPLICANT_MAX_EAPOL+1;
    check(BSDriverEapol(&driver,&eapol)==kIOReturnBadArgument,"EAPOL maximum bound");eapol.length=4;eapol.noEncrypt=2;
    check(BSDriverEapol(&driver,&eapol)==kIOReturnBadArgument,"invalid encryption flag refused");
    struct BSSupplicantKey key;memset(&key,0,sizeof(key));key.lease=(struct BSSupplicantRequest){1,sizeof(key.lease),generation};
    key.action=1;key.receivePn=0x060504030201ULL;key.material[0]=42;
    check(BSDriverKey(&driver,&key)==0,"typed key request submitted");const unsigned afterKey=mutations;
    --key.lease.generation;check(BSDriverKey(&driver,&key)==kIOReturnNotPermitted && mutations==afterKey,"key mutation never replayed in replacement epoch");
    key.lease.generation=generation;key.receivePn=0x1000000000000ULL;check(BSDriverKey(&driver,&key)==kIOReturnBadArgument,"key RSC bound before IPC");
    struct BSMlKey scoped={key,42,0,0};scoped.key.group=1;scoped.key.index=6;scoped.key.receivePn=3;
    check(BSDriverMlKey(&driver,&scoped)==kIOReturnUnsupported,"old kext never receives scoped selector");
    driver.status.capabilities|=BS_SUPPLICANT_CAP_ML_KEYS;
    check(!BSDriverMlKey(&driver,&scoped),"link zero remains distinct from the MLD");
    const unsigned afterMl=mutations;
    scoped.linkId=-1;check(BSDriverMlKey(&driver,&scoped)==kIOReturnBadArgument,"group key requires a link");
    scoped.key.group=0;scoped.key.index=0;scoped.linkId=0;
    check(BSDriverMlKey(&driver,&scoped)==kIOReturnBadArgument,"PTK requires the MLD owner");
    scoped.linkId=-1;--scoped.key.lease.generation;
    check(BSDriverMlKey(&driver,&scoped)==kIOReturnNotPermitted && mutations==afterMl,"stale ML epoch rejected before IPC");
    struct BSSupplicantPort portRequest={{1,sizeof(portRequest.lease),generation},1,0};
    check(BSDriverPort(&driver,&portRequest)==0,"typed port authorization submitted");const unsigned afterPort=mutations;
    --portRequest.lease.generation;check(BSDriverPort(&driver,&portRequest)==kIOReturnNotPermitted && mutations==afterPort,"stale authorization refused");
    portRequest.lease.generation=generation;portRequest.authorized=2;check(BSDriverPort(&driver,&portRequest)==kIOReturnBadArgument,"port boolean validated");
    struct BSSupplicantDeauthenticate deauth={{1,sizeof(deauth.lease),generation},3,0,{2,3,4,5,6,7},{0,0}};
    struct BSSupplicantManagement management={0};management.lease=deauth.lease;
    management.cookie=45;management.frequency=5180;management.length=28;
    check(BSDriverManagement(&driver,&management)==0,"typed management TX submitted");
    const unsigned afterManagement=mutations;--management.lease.generation;
    check(BSDriverManagement(&driver,&management)==kIOReturnNotPermitted && mutations==afterManagement,"management never restamped into replacement epoch");
    management.lease.generation=generation;management.length=29;
    check(BSDriverManagement(&driver,&management)==kIOReturnBadArgument && mutations==afterManagement,"management frame bounds checked before IPC");
    check(BSDriverDeauthenticate(&driver,&deauth)==0 && driver.status.generation==generation && generation>deauth.lease.generation,"successful disconnect observes replacement generation");
    const unsigned afterDeauth=mutations;
    check(BSDriverDeauthenticate(&driver,&deauth)==kIOReturnNotPermitted && mutations==afterDeauth,"old deauthentication never replayed against new connection");
    {
        struct BSSupplicantRadio radio={{1,sizeof(radio.lease),generation},BS_SUPPLICANT_RADIO_INTENT_OFF,0};
        const uint64_t before=generation;
        check(BSDriverRadio(&driver,&radio)==0 && radio_mutations==1 && driver.status.generation==before+1,
              "OFF submitted once and the new epoch observed by refresh");
        const unsigned afterOff=mutations;
        check(BSDriverRadio(&driver,&radio)==kIOReturnNotPermitted && mutations==afterOff,"stale radio lease never restamped or replayed");
        radio.lease.generation=generation;radio.intent=2;
        check(BSDriverRadio(&driver,&radio)==kIOReturnBadArgument && mutations==afterOff,"unknown intent refused before IPC");
        radio.intent=BS_SUPPLICANT_RADIO_INTENT_ON;radio.reserved=1;
        check(BSDriverRadio(&driver,&radio)==kIOReturnBadArgument && mutations==afterOff,"reserved field refused before IPC");
        radio.reserved=0;radio.lease.size=8;
        check(BSDriverRadio(&driver,&radio)==kIOReturnBadArgument && mutations==afterOff,"malformed lease refused before IPC");
        radio.lease.size=sizeof(radio.lease);
        check(BSDriverRadio(&driver,&radio)==0 && radio_mutations==2 && driver.status.generation==generation,"ON in current epoch");
    }
    BSDriverClose(&driver);BSDriverClose(&driver);
    check(closed==1 && !driver.connection,"close is idempotent");
    check(BSDriverScan(&driver)==kIOReturnNotOpen,"closed connection rejected");
    check(reads==3,"no implicit event retries");
    printf("PASS DriverConnectionTests checks=%u\n",checks);
}
