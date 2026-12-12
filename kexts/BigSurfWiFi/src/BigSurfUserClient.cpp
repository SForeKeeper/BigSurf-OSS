// SPDX-License-Identifier: BSD-3-Clause
#include "BigSurfUserClient.hpp"
#include "EventOutput.hpp"
#include <net80211/ieee80211_ioctl.h>
#include <crypto/sha1.h>
#include <net/kpi_interface.h>
#include <kern/task.h>
#include <sys/errno.h>

// The kernel SDK omits placement new. Start the selected message's lifetime
// in the client's scratch storage without allocating on the control path.
inline void *operator new(size_t,void *storage) noexcept {return storage;}

OSDefineMetaClassAndStructors(BigSurfUserClient,IOUserClient)
bool BigSurfUserClient::initWithTask(task_t task,void *security,UInt32 type,OSDictionary *properties) {
    if(type!=0 && type!=BS_SUPPLICANT_CLIENT_TYPE)return false;
    serviceClient=type==BS_SUPPLICANT_CLIENT_TYPE;
    if(serviceClient && clientHasPrivilege(task,kIOClientPrivilegeAdministrator)!=kIOReturnSuccess)return false;
    if(!IOUserClient::initWithTask(task,security,type,properties))return false;
    owningTask=task;task_reference(owningTask);return true;
}
bool BigSurfUserClient::start(IOService *provider) {
    driver=OSDynamicCast(BigSurfWiFi,provider);
    if(!driver || !IOUserClient::start(provider))return false;
    driver->retain();return true;
}
IOReturn BigSurfUserClient::releaseService(OSObject *owner,void *client,void *,void *,void *) {
    auto *controller=OSDynamicCast(BigSurfWiFi,owner);
    if(controller && controller->backend())controller->backend()->unbindSupplicant(client);
    return kIOReturnSuccess;
}
void BigSurfUserClient::stop(IOService *provider) {
    if(driver){
        if(serviceClient && driver->commandGate())driver->commandGate()->runAction(releaseService,this);
        driver->release();driver=nullptr;
    }
    IOUserClient::stop(provider);
}
void BigSurfUserClient::free(){if(owningTask){task_deallocate(owningTask);owningTask=nullptr;}IOUserClient::free();}
IOReturn BigSurfUserClient::clientClose(){
    if(serviceClient && driver && driver->commandGate())driver->commandGate()->runAction(releaseService,this);
    terminate();return kIOReturnSuccess;
}
IOReturn BigSurfUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *,OSObject *,void *) {
    if(!driver || !args || !driver->commandGate())return kIOReturnOffline;
    Request request={selector,args,this};return driver->commandGate()->runAction(action,&request);
}
IOReturn BigSurfUserClient::action(OSObject *owner,void *argument,void *,void *,void *) {
    auto *driver=OSDynamicCast(BigSurfWiFi,owner);auto *request=static_cast<Request *>(argument);
    if(!driver || driver->stopping() || !driver->backend() || !request)return kIOReturnOffline;
    return request->client->serviceClient?
        request->client->serviceControl(request->selector,request->arguments):
        request->client->control(request->selector,request->arguments);
}
IOReturn BigSurfUserClient::connect(const ioctl_associate &request) {
    if(request.version!=IOCTL_VERSION || request.nwid.len==0 || request.nwid.len>32 || request.wpa_key.len>128)return kIOReturnBadArgument;
    auto *ic=driver->backend()->com();const size_t length=request.wpa_key.len;
    char password[129]={};memcpy(password,request.wpa_key.key,length);
    if(length && (length<8 || length>64 || strnlen(password,length)!=length)){bzero(password,sizeof(password));return kIOReturnBadArgument;}
    uint8_t psk[32]={};
    if(length==64) {
        auto hex=[](char c)->int {if(c>='0' && c<='9')return c-'0';if(c>='a' && c<='f')return c-'a'+10;if(c>='A' && c<='F')return c-'A'+10;return -1;};
        for(unsigned i=0;i<32;++i){const int high=hex(password[i*2]),low=hex(password[i*2+1]);if(high<0 || low<0){bzero(password,sizeof(password));bzero(psk,sizeof(psk));return kIOReturnBadArgument;}psk[i]=static_cast<uint8_t>((high<<4)|low);}
    } else if(length && pbkdf2_sha1(password,reinterpret_cast<const uint8_t *>(request.nwid.nwid),request.nwid.len,4096,psk,sizeof(psk))!=0) {
        bzero(password,sizeof(password));return kIOReturnError;
    }
    bzero(password,sizeof(password));
    ieee80211_disable_rsn(ic);ieee80211_disable_wep(ic);
    bzero(ic->ic_des_essid,sizeof(ic->ic_des_essid));ic->ic_des_esslen=static_cast<uint8_t>(request.nwid.len);
    memcpy(ic->ic_des_essid,request.nwid.nwid,request.nwid.len);ic->ic_flags&=~IEEE80211_F_AUTO_JOIN;
    if(length) {
        memcpy(ic->ic_psk,psk,sizeof(psk));ic->ic_flags|=IEEE80211_F_PSK;
        ieee80211_wpaparams parameters={};parameters.i_enabled=1;parameters.i_protos=IEEE80211_WPA_PROTO_WPA2;
        parameters.i_akms=IEEE80211_WPA_AKM_PSK;parameters.i_ciphers=IEEE80211_WPA_CIPHER_CCMP;parameters.i_groupcipher=IEEE80211_WPA_CIPHER_CCMP;
        const int configurationResult=ieee80211_ioctl_setwpaparms(ic,&parameters);
        if(!bigsurf::configurationAccepted(configurationResult,ENETRESET)) {
            bzero(psk,sizeof(psk));bzero(ic->ic_psk,sizeof(ic->ic_psk));ic->ic_flags&=~IEEE80211_F_PSK;
            return kIOReturnBadArgument;
        }
    } else {ic->ic_flags&=~IEEE80211_F_PSK;bzero(ic->ic_psk,sizeof(ic->ic_psk));}
    bzero(psk,sizeof(psk));
    if(!(ic->ic_if.if_flags&IFF_RUNNING) && driver->enable(driver->networkInterface())!=kIOReturnSuccess)return kIOReturnIOError;
    auto *candidate=ieee80211_node_choose_bss(ic,0,nullptr);
    if(candidate)ieee80211_node_join_bss(ic,candidate,1);
    else ieee80211_new_state(ic,IEEE80211_S_SCAN,-1);
    return kIOReturnSuccess;
}
void BigSurfUserClient::captureScan() {
    resultCount=resultIndex=0;snapshot=true;auto *ic=driver->backend()->com();
    ieee80211_node *node;
    RB_FOREACH(node,ieee80211_tree,&ic->ic_tree) {
        if(resultCount==128)break;auto &entry=results[resultCount++];bzero(&entry,sizeof(entry));
        memcpy(entry.ssid,node->ni_essid,node->ni_esslen<=32?node->ni_esslen:32);memcpy(entry.bssid,node->ni_bssid,6);
        entry.rssi=static_cast<int16_t>(node->ni_rssi-100);
        // #673 a 6 GHz node's channel lies outside ic_channels[].
        {unsigned number=0;bigsurf::ht::Band band;driver->backend()->nodeChannel(node,number,band);entry.channel=number;}
        entry.ni_rsncaps=node->ni_rsncaps;entry.ni_rsncipher=static_cast<itl80211_cipher>(node->ni_rsncipher);
        entry.rsn_protos=node->ni_rsnprotos;entry.rsn_akms=node->ni_rsnakms;entry.rsn_ciphers=node->ni_rsnciphers;
        entry.rsn_groupcipher=static_cast<itl80211_cipher>(node->ni_rsngroupcipher);
        entry.rsn_groupmgmtcipher=static_cast<itl80211_cipher>(node->ni_rsngroupmgmtcipher);
        entry.supported_rsnakms=node->ni_supported_rsnakms;entry.supported_rsnprotos=node->ni_supported_rsnprotos;
    }
}
IOReturn BigSurfUserClient::control(uint32_t selector,IOExternalMethodArguments *args) {
    const bool set=(selector&IOCTL_MASK)!=0;const uint32_t operation=selector&~IOCTL_MASK;
    if(operation>=IOCTL_ID_MAX || args->scalarInputCount || args->scalarOutputCount)return kIOReturnBadArgument;
    // XNU's administrator privilege is root. Console privilege permits the
    // current interactive user and is reevaluated after user switching.
    const bool permitted=owningTask &&
        (clientHasPrivilege(owningTask,kIOClientPrivilegeAdministrator)==kIOReturnSuccess ||
         clientHasPrivilege(owningTask,"console")==kIOReturnSuccess);
    if(set && !permitted)return kIOReturnNotPrivileged;
    if(driver->backend()->supplicant().bound() && (set || operation==IOCTL_80211_SCAN))
        return kIOReturnExclusiveAccess;
    auto *ic=driver->backend()->com();
    auto input=[&](size_t size)->const void * {return args->structureInput && args->structureInputSize==size?args->structureInput:nullptr;};
    auto output=[&](size_t size)->void * {if(!args->structureOutput || args->structureOutputSize<size)return nullptr;args->structureOutputSize=size;bzero(args->structureOutput,size);return args->structureOutput;};
    switch(operation) {
    case IOCTL_80211_DRIVER_INFO: {
        if(set)return kIOReturnUnsupported;auto *info=static_cast<ioctl_driver_info *>(output(sizeof(ioctl_driver_info)));if(!info)return kIOReturnBadArgument;
        info->version=IOCTL_VERSION;strlcpy(info->fw_version,"107.b2a0d4b2k.0",sizeof(info->fw_version));strlcpy(info->driver_version,"BigSurfWiFi 0.2",sizeof(info->driver_version));
        if(auto *interface=driver->networkInterface())if(auto net=interface->getIfnet())snprintf(info->bsd_name,sizeof(info->bsd_name),"%s%d",ifnet_name(net),ifnet_unit(net));return kIOReturnSuccess;}
    case IOCTL_80211_POWER: {
        if(set){const auto *request=static_cast<const ioctl_power *>(input(sizeof(ioctl_power)));if(!request || request->version!=IOCTL_VERSION)return kIOReturnBadArgument;return request->enabled?driver->enable(driver->networkInterface()):driver->disable(driver->networkInterface());}
        auto *info=static_cast<ioctl_power *>(output(sizeof(ioctl_power)));if(!info)return kIOReturnBadArgument;info->version=IOCTL_VERSION;info->enabled=(ic->ic_if.if_flags&IFF_RUNNING)!=0;return kIOReturnSuccess;}
    case IOCTL_80211_STATE: {
        if(set)return kIOReturnUnsupported;auto *info=static_cast<ioctl_state *>(output(sizeof(ioctl_state)));if(!info)return kIOReturnBadArgument;info->version=IOCTL_VERSION;info->state=ic->ic_state;return kIOReturnSuccess;}
    case IOCTL_80211_NW_ID: {
        if(set)return kIOReturnUnsupported;auto *info=static_cast<ioctl_nw_id *>(output(sizeof(ioctl_nw_id)));if(!info)return kIOReturnBadArgument;info->version=IOCTL_VERSION;info->len=ic->ic_des_esslen;memcpy(info->nwid,ic->ic_des_essid,info->len);return kIOReturnSuccess;}
    case IOCTL_80211_NW_BSSID: {
        if(set)return kIOReturnUnsupported;auto *info=static_cast<ioctl_nw_bssid *>(output(sizeof(ioctl_nw_bssid)));if(!info)return kIOReturnBadArgument;info->version=IOCTL_VERSION;if(ic->ic_bss)memcpy(info->bssid,ic->ic_bss->ni_bssid,6);return kIOReturnSuccess;}
    case IOCTL_80211_ASSOCIATE:
    case IOCTL_80211_JOIN: {
        if(!set)return kIOReturnUnsupported;const auto *request=static_cast<const ioctl_associate *>(input(sizeof(ioctl_associate)));return request?connect(*request):kIOReturnBadArgument;}
    case IOCTL_80211_DISASSOCIATE:
        if(!set || !input(sizeof(ioctl_disassociate)))return kIOReturnBadArgument;
        ieee80211_new_state(ic,IEEE80211_S_INIT,-1);driver->disable(driver->networkInterface());return kIOReturnSuccess;
    case IOCTL_80211_SCAN:
        if(!permitted)return kIOReturnNotPrivileged;
        if(!set){auto *info=static_cast<ioctl_scan *>(output(sizeof(ioctl_scan)));if(!info)return kIOReturnBadArgument;info->version=IOCTL_VERSION;}
        snapshot=false;if(!(ic->ic_if.if_flags&IFF_RUNNING))return kIOReturnNotReady;
        ieee80211_new_state(ic,IEEE80211_S_SCAN,-1);return kIOReturnSuccess;
    case IOCTL_80211_SCAN_RESULT: {
        if(set)return kIOReturnUnsupported;auto *info=static_cast<ioctl_network_info *>(output(sizeof(ioctl_network_info)));if(!info)return kIOReturnBadArgument;
        if(!snapshot)captureScan();if(resultIndex>=resultCount){snapshot=false;return kIONoScanResult;}*info=results[resultIndex++];return kIOReturnSuccess;}
    case IOCTL_80211_STA_INFO: {
        if(set || !ic->ic_bss || !driver->backend()->authorized())return kIOReturnNotReady;
        auto *info=static_cast<ioctl_sta_info *>(output(sizeof(ioctl_sta_info)));if(!info)return kIOReturnBadArgument;
        info->version=IOCTL_VERSION;info->op_mode=ic->ic_curmode==IEEE80211_MODE_11A?ITL80211_MODE_11A:ITL80211_MODE_11G;
        {unsigned number=0;bigsurf::ht::Band band;driver->backend()->nodeChannel(ic->ic_bss,number,band);info->channel=number;}info->band_width=20;info->rssi=static_cast<int16_t>(ic->ic_bss->ni_rssi-100);
        if(ic->ic_bss->ni_txrate<ic->ic_bss->ni_rates.rs_nrates)info->rate=(ic->ic_bss->ni_rates.rs_rates[ic->ic_bss->ni_txrate]&127)/2;
        memcpy(info->ssid,ic->ic_des_essid,ic->ic_des_esslen);memcpy(info->bssid,ic->ic_bss->ni_bssid,6);return kIOReturnSuccess;}
    default:return kIOReturnUnsupported;
    }
}

// action holds the controller's command gate and has checked the backend is live.
IOReturn BigSurfUserClient::serviceControl(uint32_t selector,IOExternalMethodArguments *args) {
    if(clientHasPrivilege(owningTask,kIOClientPrivilegeAdministrator)!=kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if(args->scalarInputCount || args->scalarOutputCount)return kIOReturnBadArgument;
    auto *backend=driver->backend();auto &channel=backend->supplicant();
    if(selector==BS_SUPPLICANT_IDENTITY) {
        if(args->structureInputSize || !args->structureOutput || args->structureOutputSize<sizeof(BSSupplicantIdentity))
            return kIOReturnBadArgument;
        auto *interface=driver->networkInterface();auto net=interface?interface->getIfnet():nullptr;
        if(!net)return kIOReturnNotReady;
        BSSupplicantIdentity identity={};identity.version=BS_SUPPLICANT_ABI_VERSION;identity.size=sizeof(identity);
        memcpy(identity.address,backend->com()->ic_myaddr,6);
        snprintf(identity.interfaceName,sizeof(identity.interfaceName),"%s%d",ifnet_name(net),ifnet_unit(net));
        memcpy(args->structureOutput,&identity,sizeof(identity));args->structureOutputSize=sizeof(identity);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_STATUS) {
        if(args->structureInputSize || !args->structureOutput || args->structureOutputSize<sizeof(BSSupplicantStatus))
            return kIOReturnBadArgument;
        BSSupplicantStatus status={BS_SUPPLICANT_ABI_VERSION,sizeof(BSSupplicantStatus),channel.generation(),
            BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_AUTH_FRAMES|BS_SUPPLICANT_CAP_ASSOCIATION|BS_SUPPLICANT_CAP_EAPOL|
            BS_SUPPLICANT_CAP_CCMP_KEYS|BS_SUPPLICANT_CAP_PORT|BS_SUPPLICANT_CAP_DEAUTHENTICATE|BS_SUPPLICANT_CAP_PMF|BS_SUPPLICANT_CAP_RECOVERY|BS_SUPPLICANT_CAP_SCAN_REQUEST|BS_SUPPLICANT_CAP_THERMAL_RECOVERY|BS_SUPPLICANT_CAP_RADIO_POWER|
            BS_SUPPLICANT_CAP_ROAM|BS_SUPPLICANT_CAP_FAST_TRANSITION|BS_SUPPLICANT_CAP_ACTION_FRAMES|BS_SUPPLICANT_CAP_BSS_SELECTION|BS_SUPPLICANT_CAP_ML_DISCOVERY|
            (driver->mlAssociationEnabled?(BS_SUPPLICANT_CAP_ML_ASSOC|BS_SUPPLICANT_CAP_ML_KEYS|BS_SUPPLICANT_CAP_ML_RECONFIG):0U),
            channel.bound()?1U:0U,backend->authorized()?1U:0U,channel.queued()};
        memcpy(args->structureOutput,&status,sizeof(status));args->structureOutputSize=sizeof(status);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_ML_INFO) {
        if(!driver->mlAssociationEnabled)return kIOReturnUnsupported;
        if(!args->structureInput || args->structureInputSize!=sizeof(BSMlQuery) ||
           !args->structureOutput || args->structureOutputSize<sizeof(BSMlAssociationInfo))return kIOReturnBadArgument;
        BSMlQuery query;memcpy(&query,args->structureInput,sizeof(query));
        if(!channel.accepts(this,query.lease))return kIOReturnNotPermitted;
        auto &info=*::new (&scratch.info) BSMlAssociationInfo;
        if(!backend->mlInfo(query,info))return kIOReturnNotReady;
        memcpy(args->structureOutput,&info,sizeof(info));args->structureOutputSize=sizeof(info);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_RADIO_STATUS) {
        // Observation only: no binding, lease or side effect, like STATUS.
        if(args->structureInputSize || !args->structureOutput || args->structureOutputSize<sizeof(BSSupplicantRadioStatus))
            return kIOReturnBadArgument;
        BSSupplicantRadioStatus status={};backend->radioStatus(status);
        memcpy(args->structureOutput,&status,sizeof(status));args->structureOutputSize=sizeof(status);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_CHANNELS) {
        if(args->structureInputSize || !args->structureOutput || args->structureOutputSize<sizeof(BSSupplicantChannels))
            return kIOReturnBadArgument;
        BSSupplicantChannels channels={};backend->channelStatus(channels);
        memcpy(args->structureOutput,&channels,sizeof(channels));args->structureOutputSize=sizeof(channels);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_LINK) {
        // Observation only, like RADIO_STATUS.
        if(args->structureInputSize || !args->structureOutput || args->structureOutputSize<sizeof(BSSupplicantLink))
            return kIOReturnBadArgument;
        BSSupplicantLink link={};backend->linkStatus(link);
        memcpy(args->structureOutput,&link,sizeof(link));args->structureOutputSize=sizeof(link);
        return kIOReturnSuccess;
    }
    if(selector==BS_SUPPLICANT_RADIO) {
        if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantRadio) || args->structureOutputSize)
            return kIOReturnBadArgument;
        BSSupplicantRadio request;memcpy(&request,args->structureInput,sizeof(request));
        // Same owner and current-generation lease rule as every other mutation.
        if(!channel.accepts(this,request.lease))return kIOReturnNotPermitted;
        const auto result=backend->radioSupplicant(request);
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_SCAN_REQUEST || selector==BS_SUPPLICANT_ML_PROBE) {
        const bool ml=selector==BS_SUPPLICANT_ML_PROBE;
        const size_t size=ml?sizeof(BSSupplicantMlProbe):sizeof(BSSupplicantScan);
        if(!args->structureInput || args->structureInputSize!=size || args->structureOutputSize)return kIOReturnBadArgument;
        BSSupplicantMlProbe request={};memcpy(&request,args->structureInput,size);
        if(!channel.accepts(this,request.scan.lease))return kIOReturnNotPermitted;
        const auto result=backend->scanSupplicant(&request.scan,ml?&request.target:nullptr);
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_MANAGEMENT) {
        if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantManagement) || args->structureOutputSize)return kIOReturnBadArgument;
        auto &request=*::new (&scratch.management) BSSupplicantManagement;
        memcpy(&request,args->structureInput,sizeof(request));
        if(!channel.accepts(this,request.lease))return kIOReturnNotPermitted;
        const auto result=backend->managementSupplicant(request);
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_ML_RESTORE) {
        if(!driver->mlAssociationEnabled || !args->structureInput ||
           args->structureInputSize!=sizeof(BSMlRestore) || args->structureOutputSize)return kIOReturnBadArgument;
        BSMlRestore request;
        memcpy(&request,args->structureInput,sizeof(request));
        if(!channel.accepts(this,request.query.lease))return kIOReturnNotPermitted;
        switch(backend->restoreMlLink(request)) {
        case bigsurf::Error::None:return kIOReturnSuccess;
        case bigsurf::Error::Busy:return kIOReturnBusy;
        case bigsurf::Error::NoCandidate:return kIOReturnNotFound;
        default:return kIOReturnBadArgument;
        }
    }
    if(selector==BS_SUPPLICANT_ROAM) {
        if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantRoam) || args->structureOutputSize)
            return kIOReturnBadArgument;
        BSSupplicantRoam request;memcpy(&request,args->structureInput,sizeof(request));
        if(!channel.accepts(this,request.leave.lease))return kIOReturnNotPermitted;
        const auto result=backend->roamSupplicant(request);
        if(result==bigsurf::Error::NoCandidate)return kIOReturnNotFound;
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_DEAUTHENTICATE) {
        if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantDeauthenticate) || args->structureOutputSize)return kIOReturnBadArgument;
        BSSupplicantDeauthenticate request;memcpy(&request,args->structureInput,sizeof(request));
        if(!channel.accepts(this,request.lease))return kIOReturnNotPermitted;
        const auto result=backend->deauthenticateSupplicant(request);
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_KEY || selector==BS_SUPPLICANT_ML_KEY || selector==BS_SUPPLICANT_PORT) {
        if(!args->structureInput || args->structureOutputSize)return kIOReturnBadArgument;
        bigsurf::Error result=bigsurf::Error::Invalid;
        if(selector==BS_SUPPLICANT_ML_KEY) {
            if(!driver->mlAssociationEnabled)return kIOReturnUnsupported;
            if(args->structureInputSize!=sizeof(BSMlKey))return kIOReturnBadArgument;
            auto &request=*::new (&scratch.key) BSMlKey;
            memcpy(&request,args->structureInput,sizeof(request));
            const bool accepted=channel.accepts(this,request.key.lease);
            if(accepted)result=backend->mlKeySupplicant(request);
            volatile uint8_t *secret=reinterpret_cast<volatile uint8_t *>(&request);
            for(size_t i=0;i<sizeof(request);++i)secret[i]=0;
            if(!accepted)return kIOReturnNotPermitted;
        } else if(selector==BS_SUPPLICANT_KEY) {
            if(args->structureInputSize!=sizeof(BSSupplicantKey))return kIOReturnBadArgument;
            BSSupplicantKey request;memcpy(&request,args->structureInput,sizeof(request));
            const bool accepted=channel.accepts(this,request.lease);
            if(accepted)result=backend->keySupplicant(request);
            volatile uint8_t *secret=reinterpret_cast<volatile uint8_t *>(&request);
            for(size_t i=0;i<sizeof(request);++i)secret[i]=0;
            if(!accepted)return kIOReturnNotPermitted;
        } else {
            if(args->structureInputSize!=sizeof(BSSupplicantPort))return kIOReturnBadArgument;
            BSSupplicantPort request;memcpy(&request,args->structureInput,sizeof(request));
            if(!channel.accepts(this,request.lease))return kIOReturnNotPermitted;
            result=backend->portSupplicant(request);
        }
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_EAPOL) {
        if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantEapol) || args->structureOutputSize)
            return kIOReturnBadArgument;
        auto &request=*::new (&scratch.eapol) BSSupplicantEapol;
        memcpy(&request,args->structureInput,sizeof(request));
        if(!channel.accepts(this,request.lease))return kIOReturnNotPermitted;
        const auto result=backend->eapolSupplicant(request);
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_ASSOCIATE || selector==BS_SUPPLICANT_ML_ASSOC) {
        const bool ml=selector==BS_SUPPLICANT_ML_ASSOC;
        if(ml && !driver->mlAssociationEnabled)return kIOReturnUnsupported;
        const size_t size=ml?sizeof(BSMlAssociate):sizeof(BSSupplicantAssociate);
        if(!args->structureInput || args->structureInputSize!=size ||
           (ml?(!args->structureOutput || args->structureOutputSize!=sizeof(uint16_t)):args->structureOutputSize!=0))
            return kIOReturnBadArgument;
        auto &input=*::new (&scratch.associate) BSMlAssociate;
        memcpy(&input,args->structureInput,size);
        if(!channel.accepts(this,input.association.lease))return kIOReturnNotPermitted;
        uint16_t refused=0;
        const auto result=backend->associateSupplicant(input.association,ml?&input.setup:nullptr,ml?&refused:nullptr);
        if(ml && (result==bigsurf::Error::None || refused)) {
            memcpy(args->structureOutput,&refused,sizeof(refused));args->structureOutputSize=sizeof(refused);
            return kIOReturnSuccess;
        }
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(selector==BS_SUPPLICANT_AUTHENTICATE || selector==BS_SUPPLICANT_ML_AUTH) {
        const bool ml=selector==BS_SUPPLICANT_ML_AUTH;
        if(ml && !driver->mlAssociationEnabled)return kIOReturnUnsupported;
        const size_t size=ml?sizeof(BSMlAuth):sizeof(BSSupplicantAuth);
        if(!args->structureInput || args->structureInputSize!=size || args->structureOutputSize)return kIOReturnBadArgument;
        auto &input=*::new (&scratch.auth) BSMlAuth;
        memcpy(&input,args->structureInput,size);
        if(!channel.accepts(this,input.auth.lease))return kIOReturnNotPermitted;
        const auto result=backend->authenticateSupplicant(input.auth,ml?&input.ap:nullptr);
        if(result==bigsurf::Error::NoCandidate)return kIOReturnNotFound;
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        if(result==bigsurf::Error::Busy)return kIOReturnBusy;
        if(result==bigsurf::Error::Invalid)return kIOReturnBadArgument;
        if(result==bigsurf::Error::NotReady)return kIOReturnNotReady;
        return kIOReturnIOError;
    }
    if(!args->structureInput || args->structureInputSize!=sizeof(BSSupplicantRequest))return kIOReturnBadArgument;
    BSSupplicantRequest request;memcpy(&request,args->structureInput,sizeof(request));
    if(request.version!=BS_SUPPLICANT_ABI_VERSION || request.size!=sizeof(request))return kIOReturnBadArgument;
    if(selector==BS_SUPPLICANT_BIND) {
        if(args->structureOutputSize || request.generation!=channel.generation())return kIOReturnBadArgument;
        return backend->bindSupplicant(this)?kIOReturnSuccess:kIOReturnExclusiveAccess;
    }
    if(!channel.accepts(this,request))return kIOReturnNotPermitted;
    if(selector==BS_SUPPLICANT_READ_EVENT) {
        const auto *event=channel.front();if(!event)return kIOReturnNotReady;
        const size_t size=offsetof(BSSupplicantEvent,data)+event->length;
        if(args->structureOutputDescriptor) {
            const auto result=bigsurf::copyEventToDescriptor(*args->structureOutputDescriptor,event,size,args->structureOutputDescriptorSize);
            if(result==bigsurf::EventOutputResult::NoSpace)return kIOReturnNoSpace;
            if(result!=bigsurf::EventOutputResult::Copied)return kIOReturnIOError;
            args->structureOutputDescriptorSize=static_cast<uint32_t>(size);
        } else {
            if(!args->structureOutput || args->structureOutputSize<size)return kIOReturnNoSpace;
            memcpy(args->structureOutput,event,size);args->structureOutputSize=static_cast<uint32_t>(size);
        }
        // A failed copy must leave the event queued for a later successful read.
        channel.pop();return kIOReturnSuccess;
    }
    if(args->structureOutputSize)return kIOReturnBadArgument;
    if(selector==BS_SUPPLICANT_UNBIND){backend->unbindSupplicant(this);return kIOReturnSuccess;}
    if(selector==BS_SUPPLICANT_DISCONNECT){backend->disable();return kIOReturnSuccess;}
    if(selector==BS_SUPPLICANT_SCAN) {
        const auto result=backend->scanSupplicant();
        if(result==bigsurf::Error::None)return kIOReturnSuccess;
        return result==bigsurf::Error::Busy?kIOReturnBusy:kIOReturnIOError;
    }
    return kIOReturnUnsupported;
}
