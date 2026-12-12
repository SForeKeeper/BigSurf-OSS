/* SPDX-License-Identifier: BSD-3-Clause */
#include "DriverConnection.h"
#include <stddef.h>
#include <string.h>
static IOReturn request(struct BSDriverConnection *driver,uint32_t selector,void *output,size_t *size) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    struct BSSupplicantRequest input={BS_SUPPLICANT_ABI_VERSION,sizeof(input),driver->status.generation};
    return IOConnectCallStructMethod(driver->connection,selector,&input,sizeof(input),output,size);
}
IOReturn BSDriverRefresh(struct BSDriverConnection *driver) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    struct BSSupplicantStatus status={0};size_t size=sizeof(status);
    IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_STATUS,NULL,0,&status,&size);
    if(result!=kIOReturnSuccess)return result;
    if(size!=sizeof(status) || status.version!=BS_SUPPLICANT_ABI_VERSION || status.size!=sizeof(status) ||
       !status.generation || status.bound>1 || status.authorized>1)return kIOReturnBadMessageID;
    driver->status=status;return kIOReturnSuccess;
}
IOReturn BSDriverOpen(struct BSDriverConnection *driver) {
    if(!driver)return kIOReturnBadArgument;
    memset(driver,0,sizeof(*driver));
    io_service_t service=IOServiceGetMatchingService(kIOMasterPortDefault,IOServiceMatching("BigSurfWiFi"));
    if(!service)return kIOReturnNotFound;
    IOReturn result=IOServiceOpen(service,mach_task_self(),BS_SUPPLICANT_CLIENT_TYPE,&driver->connection);
    IOObjectRelease(service);
    if(result==kIOReturnSuccess)result=BSDriverRefresh(driver);
    if(result==kIOReturnSuccess) {
        size_t size=sizeof(driver->identity);
        result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_IDENTITY,NULL,0,&driver->identity,&size);
        unsigned any=0;for(unsigned i=0;i<6;++i)any|=driver->identity.address[i];
        if(result==kIOReturnSuccess && (size!=sizeof(driver->identity) ||
           driver->identity.version!=BS_SUPPLICANT_ABI_VERSION || driver->identity.size!=sizeof(driver->identity) ||
           driver->identity.reserved[0] || driver->identity.reserved[1] || !any || (driver->identity.address[0]&1) ||
           !driver->identity.interfaceName[0] || !memchr(driver->identity.interfaceName,0,sizeof(driver->identity.interfaceName))))
            result=kIOReturnBadMessageID;
    }
    if(result!=kIOReturnSuccess)BSDriverClose(driver);
    return result;
}
void BSDriverClose(struct BSDriverConnection *driver) {
    if(!driver)return;
    if(driver->connection)IOServiceClose(driver->connection);
    memset(driver,0,sizeof(*driver));
}
IOReturn BSDriverBind(struct BSDriverConnection *driver) {
    IOReturn result=BSDriverRefresh(driver);if(result!=kIOReturnSuccess)return result;
    result=request(driver,BS_SUPPLICANT_BIND,NULL,NULL);
    return result==kIOReturnSuccess?BSDriverRefresh(driver):result;
}
IOReturn BSDriverChannels(struct BSDriverConnection *driver,struct BSSupplicantChannels *channels) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!channels)return kIOReturnBadArgument;
    struct BSSupplicantChannels out={0};size_t size=sizeof(out);
    IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_CHANNELS,NULL,0,&out,&size);
    if(result!=kIOReturnSuccess)return result;
    if(size!=sizeof(out) || out.version!=BS_SUPPLICANT_ABI_VERSION || out.size!=sizeof(out) ||
       out.count>BS_SUPPLICANT_MAX_CHANNELS || out.rateCount2G>BS_SUPPLICANT_MAX_RATES ||
       out.rateCount5G>BS_SUPPLICANT_MAX_RATES)return kIOReturnBadMessageID;
    for(unsigned i=0;i<out.count;++i) {
        const struct BSSupplicantChannel *c=&out.channels[i];
        if(!c->number || c->number>196 || c->frequency!=(c->number<=14?
           (c->number==14?2484:2407+c->number*5):5000+c->number*5) ||
           (c->flags&~(BS_SUPPLICANT_CHANNEL_DISABLED|BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR)))
            return kIOReturnBadMessageID;
    }
    *channels=out;return kIOReturnSuccess;
}
IOReturn BSDriverScan(struct BSDriverConnection *driver) {
    return request(driver,BS_SUPPLICANT_SCAN,NULL,NULL);
}
// A new selector leaves the fixed-size v1 scan usable with older services.
IOReturn BSDriverMlProbe(struct BSDriverConnection *driver,const struct BSSupplicantMlProbe *request) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_DISCOVERY))return kIOReturnUnsupported;
    if(!request || request->scan.lease.size!=sizeof(request->scan.lease) ||
       request->scan.lease.version!=BS_SUPPLICANT_ABI_VERSION || request->scan.frequencyCount!=1 ||
       request->scan.ssidCount!=1 || request->target.length<6 ||
       request->target.length>sizeof(request->target.ie))return kIOReturnBadArgument;
    if(request->scan.lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_PROBE,request,sizeof(*request),NULL,NULL);
}
IOReturn BSDriverScanRequest(struct BSDriverConnection *driver,const struct BSSupplicantScan *scan) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!scan || scan->lease.version!=BS_SUPPLICANT_ABI_VERSION || scan->lease.size!=sizeof(scan->lease) ||
       scan->ssidCount>BS_SUPPLICANT_MAX_SCAN_SSIDS || scan->frequencyCount>BS_SUPPLICANT_MAX_SCAN_FREQUENCIES ||
       scan->reserved[0] || scan->reserved[1])return kIOReturnBadArgument;
    for(unsigned i=0;i<scan->ssidCount;++i)if(scan->ssids[i].length>32 || scan->ssids[i].reserved[0] ||
        scan->ssids[i].reserved[1] || scan->ssids[i].reserved[2])return kIOReturnBadArgument;
    if(scan->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST))return kIOReturnUnsupported;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_SCAN_REQUEST,scan,sizeof(*scan),NULL,NULL);
}
IOReturn BSDriverDisconnect(struct BSDriverConnection *driver) {
    IOReturn result=request(driver,BS_SUPPLICANT_DISCONNECT,NULL,NULL);
    return result==kIOReturnSuccess?BSDriverRefresh(driver):result;
}
_Static_assert(sizeof(struct BSMlAuth)<=4096 && sizeof(struct BSMlAssociate)<=4096,"IOKit inline ML requests");
// The extension selectors fit in IOKit's inline input buffer. V1 callers
// keep their original method numbers and sizes when either peer lacks ML.
IOReturn BSDriverMlAuth(struct BSDriverConnection *driver,const struct BSSupplicantAuth *auth,const struct BSMlPeer *ap) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!auth || !ap)return kIOReturnBadArgument;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_ASSOC))return kIOReturnUnsupported;
    if(driver->status.generation!=auth->lease.generation)return kIOReturnNotPermitted;
    struct BSMlAuth input={*auth,*ap};
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_AUTH,&input,sizeof(input),NULL,NULL);
}
IOReturn BSDriverMlAssociate(struct BSDriverConnection *driver,const struct BSSupplicantAssociate *assoc,const struct BSMlSetup *setup,uint16_t *refused) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!assoc || !setup || !refused)return kIOReturnBadArgument;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_ASSOC))return kIOReturnUnsupported;
    if(driver->status.generation!=assoc->lease.generation)return kIOReturnNotPermitted;
    struct BSMlAssociate input={*assoc,*setup};
    input.setup.ap.reserved=!!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_RECONFIG);
    *refused=0;size_t size=sizeof(*refused);
    IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_ASSOC,&input,sizeof(input),refused,&size);
    if(result!=kIOReturnSuccess)return result;
    if(size!=sizeof(*refused) || (*refused&~setup->requested))return kIOReturnBadMessageID;
    return *refused?kIOReturnNotFound:kIOReturnSuccess;
}
IOReturn BSDriverMlInfo(struct BSDriverConnection *driver,const struct BSMlQuery *query,struct BSMlAssociationInfo *info) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!query || !info)return kIOReturnBadArgument;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_ASSOC))return kIOReturnUnsupported;
    size_t size=sizeof(*info);
    IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_INFO,query,sizeof(*query),info,&size);
    if(result==kIOReturnSuccess && (size!=sizeof(*info) || memcmp(&info->query,query,sizeof(*query))))return kIOReturnBadMessageID;
    return result;
}
IOReturn BSDriverAuthenticate(struct BSDriverConnection *driver,const struct BSSupplicantAuth *auth) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!auth || auth->lease.version!=BS_SUPPLICANT_ABI_VERSION || auth->lease.size!=sizeof(auth->lease) ||
       !auth->cookie || auth->reserved || !auth->ssidLength || auth->ssidLength>32 ||
       auth->length<30 || auth->length>BS_SUPPLICANT_MAX_TX_FRAME)return kIOReturnBadArgument;
    // A queued frame belongs to the generation in which it was created.
    if(auth->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_AUTHENTICATE,auth,sizeof(*auth),NULL,NULL);
}
IOReturn BSDriverAssociate(struct BSDriverConnection *driver,const struct BSSupplicantAssociate *association) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!association || association->lease.version!=BS_SUPPLICANT_ABI_VERSION || association->lease.size!=sizeof(association->lease) ||
       !association->cookie || (association->flags&~BS_SUPPLICANT_ASSOC_REASSOCIATE) ||
       (association->flags && !(driver->status.capabilities&BS_SUPPLICANT_CAP_ROAM)) || association->reserved2 || !association->ssidLength ||
       association->ssidLength>32 || association->ieLength>BS_SUPPLICANT_MAX_ASSOC_IES ||
       association->security>BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF || !association->listenInterval)return kIOReturnBadArgument;
    if(association->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ASSOCIATE,association,sizeof(*association),NULL,NULL);
}
IOReturn BSDriverEapol(struct BSDriverConnection *driver,const struct BSSupplicantEapol *eapol) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!eapol || eapol->lease.version!=BS_SUPPLICANT_ABI_VERSION || eapol->lease.size!=sizeof(eapol->lease) ||
       !eapol->cookie || eapol->reserved[0] || eapol->reserved[1] || eapol->noEncrypt>1 ||
       eapol->length<4 || eapol->length>BS_SUPPLICANT_MAX_EAPOL ||
       4U+((unsigned)eapol->data[2]<<8)+eapol->data[3]!=eapol->length)return kIOReturnBadArgument;
    if(eapol->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_EAPOL,eapol,sizeof(*eapol),NULL,NULL);
}
static int validKey(const struct BSSupplicantKey *key,unsigned maxIndex) {
    return key && key->lease.version==BS_SUPPLICANT_ABI_VERSION && key->lease.size==sizeof(key->lease) &&
        key->action<=1 && key->group<=1 && key->index<=maxIndex && (key->group || !key->index) &&
        !key->reserved && !key->reserved2[0] && !key->reserved2[1] && key->receivePn<=0xffffffffffffULL;
}
// An ML key names its association and its IEEE owner. The kernel resolves
// that owner to the current firmware station under the controller gate.
IOReturn BSDriverMlRestore(struct BSDriverConnection *driver,const struct BSMlRestore *request) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_RECONFIG))return kIOReturnUnsupported;
    if(!request || request->linkId>=BS_ML_LINKS || !request->query.cookie)return kIOReturnBadArgument;
    if(request->query.lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_RESTORE,request,sizeof(*request),NULL,NULL);
}
IOReturn BSDriverMlKey(struct BSDriverConnection *driver,const struct BSMlKey *input) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ML_KEYS))return kIOReturnUnsupported;
    if(!input || !input->cookie || input->reserved)return kIOReturnBadArgument;
    const struct BSSupplicantKey *key=&input->key;
    if(!validKey(key,7))return kIOReturnBadArgument;
    if(key->group ? (input->linkId<0 || input->linkId>=BS_ML_LINKS) : input->linkId!=-1)
        return kIOReturnBadArgument;
    if(key->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_ML_KEY,input,sizeof(*input),NULL,NULL);
}
IOReturn BSDriverKey(struct BSDriverConnection *driver,const struct BSSupplicantKey *key) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!validKey(key,5))return kIOReturnBadArgument;
    if(key->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_KEY,key,sizeof(*key),NULL,NULL);
}
IOReturn BSDriverPort(struct BSDriverConnection *driver,const struct BSSupplicantPort *port) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!port || port->lease.version!=BS_SUPPLICANT_ABI_VERSION || port->lease.size!=sizeof(port->lease) ||
       port->authorized>1 || port->reserved)return kIOReturnBadArgument;
    if(port->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_PORT,port,sizeof(*port),NULL,NULL);
}
static IOReturn leave(struct BSDriverConnection *driver,const struct BSSupplicantDeauthenticate *deauth,
                      uint32_t selector,const void *input,size_t size) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!deauth || deauth->lease.version!=BS_SUPPLICANT_ABI_VERSION || deauth->lease.size!=sizeof(deauth->lease) ||
       !deauth->reason || deauth->reason>65535 || (deauth->flags&~BS_SUPPLICANT_DEAUTH_ROAM) ||
       (deauth->flags && !(driver->status.capabilities&BS_SUPPLICANT_CAP_ROAM)) || deauth->reserved2[0] || deauth->reserved2[1])return kIOReturnBadArgument;
    if(deauth->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    const IOReturn result=IOConnectCallStructMethod(driver->connection,selector,input,size,NULL,NULL);
    if(result!=kIOReturnSuccess)return result;
    const IOReturn observed=BSDriverRefresh(driver);if(observed!=kIOReturnSuccess)return observed;
    return driver->status.generation==deauth->lease.generation+1 && driver->status.bound && !driver->status.authorized?kIOReturnSuccess:kIOReturnBadMessageID;
}
IOReturn BSDriverDeauthenticate(struct BSDriverConnection *driver,const struct BSSupplicantDeauthenticate *deauth) {
    return leave(driver,deauth,BS_SUPPLICANT_DEAUTHENTICATE,deauth,sizeof(*deauth));
}
IOReturn BSDriverRoam(struct BSDriverConnection *driver,const struct BSSupplicantRoam *request) {
    if(!driver || !request || !(driver->status.capabilities&BS_SUPPLICANT_CAP_BSS_SELECTION))return kIOReturnUnsupported;
    return leave(driver,&request->leave,BS_SUPPLICANT_ROAM,request,sizeof(*request));
}
IOReturn BSDriverManagement(struct BSDriverConnection *driver,const struct BSSupplicantManagement *management) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!management || management->lease.version!=BS_SUPPLICANT_ABI_VERSION || management->lease.size!=sizeof(management->lease) ||
       !management->cookie || management->length!=28 || management->frequency<2412 || management->frequency>5905)return kIOReturnBadArgument;
    if(management->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    return IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_MANAGEMENT,management,sizeof(*management),NULL,NULL);
}
IOReturn BSDriverReadEvent(struct BSDriverConnection *driver,struct BSSupplicantEvent *event) {
    if(!driver || !event)return kIOReturnBadArgument;
    memset(event,0,sizeof(*event));size_t size=sizeof(*event);
    IOReturn result=request(driver,BS_SUPPLICANT_READ_EVENT,event,&size);
    // Epoch changes cancel old operations. Refresh observation only; never
    // replay a mutating operation against a replacement connection implicitly.
    if(result==kIOReturnNotPermitted){BSDriverRefresh(driver);return result;}
    if(result!=kIOReturnSuccess)return result;
    if(size<offsetof(struct BSSupplicantEvent,data) || event->length>BS_SUPPLICANT_MAX_FRAME ||
       size!=offsetof(struct BSSupplicantEvent,data)+event->length ||
       event->version!=BS_SUPPLICANT_ABI_VERSION || event->reserved ||
       event->generation!=driver->status.generation ||
       event->sequence<=driver->lastEventSequence)return kIOReturnBadMessageID;
    driver->lastEventSequence=event->sequence;return kIOReturnSuccess;
}
IOReturn BSDriverRadio(struct BSDriverConnection *driver,const struct BSSupplicantRadio *radio) {
    if(!driver || !driver->connection)return kIOReturnNotOpen;
    if(!radio || radio->lease.version!=BS_SUPPLICANT_ABI_VERSION || radio->lease.size!=sizeof(radio->lease) ||
       radio->intent>BS_SUPPLICANT_RADIO_INTENT_ON || radio->reserved)return kIOReturnBadArgument;
    if(radio->lease.generation!=driver->status.generation)return kIOReturnNotPermitted;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER))return kIOReturnUnsupported;
    const IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_RADIO,radio,sizeof(*radio),NULL,NULL);
    // Success may create a new epoch (OFF). Callers validate it via its event.
    if(result!=kIOReturnSuccess)return result;
    return BSDriverRefresh(driver);
}
IOReturn BSDriverRadioStatus(struct BSDriverConnection *driver,struct BSSupplicantRadioStatus *status) {
    if(!driver || !status)return kIOReturnBadArgument;
    memset(status,0,sizeof(*status));
    if(!driver->connection)return kIOReturnNotOpen;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER))return kIOReturnUnsupported;
    struct BSSupplicantRadioStatus observed={0};size_t size=sizeof(observed);
    const IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_RADIO_STATUS,NULL,0,&observed,&size);
    if(result!=kIOReturnSuccess)return result;
    if(size!=sizeof(observed) || observed.version!=BS_SUPPLICANT_ABI_VERSION || observed.size!=sizeof(observed) ||
       !observed.generation || observed.intent>BS_SUPPLICANT_RADIO_INTENT_ON ||
       observed.state<BS_SUPPLICANT_RADIO_STATE_ON || observed.state>BS_SUPPLICANT_RADIO_STATE_FAILED ||
       observed.hardwareKill>BS_SUPPLICANT_RFKILL_BLOCKED || observed.firmwareRunning>1 || observed.bound>1 ||
       (observed.state==BS_SUPPLICANT_RADIO_STATE_OFF && (observed.intent!=BS_SUPPLICANT_RADIO_INTENT_OFF || observed.firmwareRunning)) ||
       (observed.failure && observed.state!=BS_SUPPLICANT_RADIO_STATE_FAILED))
        return kIOReturnBadMessageID;
    *status=observed;return kIOReturnSuccess;
}
IOReturn BSDriverLink(struct BSDriverConnection *driver,struct BSSupplicantLink *link) {
    if(!driver || !link)return kIOReturnBadArgument;
    memset(link,0,sizeof(*link));
    if(!driver->connection)return kIOReturnNotOpen;
    if(!(driver->status.capabilities&BS_SUPPLICANT_CAP_ROAM))return kIOReturnUnsupported;
    struct BSSupplicantLink observed={0};size_t size=sizeof(observed);
    const IOReturn result=IOConnectCallStructMethod(driver->connection,BS_SUPPLICANT_LINK,NULL,0,&observed,&size);
    if(result!=kIOReturnSuccess)return result;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=observed.bssid[i];
    if(size!=sizeof(observed) || observed.version!=BS_SUPPLICANT_ABI_VERSION || observed.size!=sizeof(observed) ||
       !observed.generation || observed.associated>1 || observed.reserved[0] || observed.reserved[1] ||
       observed.signalDbm>0 || observed.signalDbm<-127 || (observed.signalDbm && observed.beacons<4) ||
       (observed.associated ? (!any || (observed.bssid[0]&1) || observed.frequency<2412 || observed.frequency>5905) :
        (any || observed.frequency || observed.beacons || observed.signalDbm)))
        return kIOReturnBadMessageID;
    *link=observed;return kIOReturnSuccess;
}
