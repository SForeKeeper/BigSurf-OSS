// SPDX-License-Identifier: BSD-3-Clause
#include "ItlMld.hpp"
#include "BiosPolicyCommands.hpp"
#include "TopResetControl.hpp"
#include <net80211/ieee80211_ioctl.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <net/kpi_interface.h>
using namespace bigsurf;
OSDefineMetaClassAndStructors(ItlMld,OSObject)
namespace {
constexpr uint16_t channelNumbers[51]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,
    36,40,44,48,52,56,60,64,68,72,76,80,84,88,92,96,100,104,108,112,116,120,124,128,132,136,140,144,
    149,153,157,161,165,169,173,177,181};
ItlMld *backend(ieee80211com *ic) {return static_cast<ItlMld *>(ic->ic_softc);}
uint64_t monotonicMilliseconds() {
    uint64_t uptime=0,nanoseconds=0;clock_get_uptime(&uptime);absolutetime_to_nanoseconds(uptime,&nanoseconds);
    return nanoseconds/1000000;
}
}

Error ItlMld::command(CommandId id,const void *payload,size_t length,uint8_t fallback,unsigned timeoutMs) {
    if(enabled && !mccWork.starting && policyBlocked()){mccWork.interrupted=true;return Error::NotReady;}
    controller->setProperty("LastFirmwareCommand",(unsigned(id.group)<<8)|id.opcode,32);
    size_t responseSize=sizeof(response);
    const auto error=transport->send(id,{static_cast<const uint8_t *>(payload),length},response,responseSize,timeoutMs,fallback);
    controller->setProperty("LastFirmwareCommandError",static_cast<unsigned>(error),32);
    if(error!=Error::None)return error;
    // Commands below use transport acknowledgements, except callers explicitly
    // requesting a structured response. Generic response status is not inferred
    // from the group-id byte in the RX header.
    return Error::None;
}
Error ItlMld::initializePhy() {
    auto *firmware=OSDynamicCast(OSData,transport->getProperty("FirmwareImage"));
    if(!firmware)return Error::Invalid;
    const auto *bytes=static_cast<const uint8_t *>(firmware->getBytesNoCopy());
    wire::PhyConfiguration config={};bool havePhy=false,haveCalibration=false;
    for(size_t pos=88;pos<firmware->getLength();) {
        uint32_t type=bigsurf::u32(bytes+pos),length=bigsurf::u32(bytes+pos+4);pos+=8;
        if(type==23 && length==4){config.configuration=bigsurf::u32(bytes+pos);havePhy=true;}
        if(type==22 && length==12 && bigsurf::u32(bytes+pos)==0){config.flowTrigger=bigsurf::u32(bytes+pos+4);config.eventTrigger=bigsurf::u32(bytes+pos+8);haveCalibration=true;}
        pos+=(size_t(length)+3)&~size_t(3);
    }
    if(!havePhy || !haveCalibration)return Error::Invalid;
    if(!transport->armNotification({0,4}))return Error::Busy;
    const uint32_t flags=4;
    Error result=command(Init,&flags,sizeof(flags),1);
    if(result==Error::None)result=command(PhyConfiguration,&config,sizeof(config));
    if(result!=Error::None)return result;
    size_t size=sizeof(response);return transport->waitNotification(response,size,2000);
}
Error ItlMld::loadNvm() {
    const uint32_t zero=0;size_t size=sizeof(response);
    Error result=transport->send(NvmGetInfo,{reinterpret_cast<const uint8_t *>(&zero),4},response,size);
    if(result!=Error::None)return result;
    uint8_t address[6]={};
    if(transport->commandVersions().notification(NvmGetInfo)!=5 || !nvm.parse({response,size}) || !transport->hardwareAddress(address))return Error::Firmware;
    // A restarted radio must retain the identity already leased to userspace.
    if(attached && memcmp(address,radio.ic_myaddr,sizeof(address)))return Error::Firmware;
    memcpy(radio.ic_myaddr,address,sizeof(address));
    memcpy(resources.local,address,sizeof(address));memcpy(legacyLink.local,address,sizeof(address));
    // #90: the NVM's own 6 GHz entries (before any MCC map).
    controller->setProperty("NvmChannelCount",nvm.count,8);
    // NVM MAC SKU flags: 11n B2, 11ac B3, 11ax B4 (HE advertised), MIMO disabled B5.
    controller->setProperty("NvmSku",nvm.sku,32);
    // #669 iwl_init_channel_map vht160_supported: we advertise VHT 160 MHz.
    controller->setProperty("NvmVht160",ht::vht160Supported(nvm.channels,nvm.count,nvm.sku));
    controller->setProperty("Nvm6GhzValid",ht::wideReport(nvm.channels,nvm.count,0).sixValid,8);
    // #672 the 6 GHz sband before an MCC map (iwl_init_channel_map).
    sixBand.nvm(nvm.channels,nvm.count,nvm.sku);
    six::channelTable(sixBand,sixChannels,IEEE80211_CHAN_5GHZ|IEEE80211_CHAN_OFDM,IEEE80211_CHAN_PASSIVE);
    bzero(radio.ic_channels,sizeof(radio.ic_channels));
    // Initialize channels from firmware NVM; current MCC further restricts them.
    for(unsigned i=0;i<51 && i<nvm.count;++i) {
        const unsigned number=channelNumbers[i];auto &channel=radio.ic_channels[number];
        if(!(nvm.channels[i]&1))continue;
        channel.ic_freq=static_cast<uint16_t>(number<=14?(number==14?2484:2407+number*5):5000+number*5);
        channel.ic_flags=number<=14?IEEE80211_CHAN_2GHZ|IEEE80211_CHAN_CCK|IEEE80211_CHAN_OFDM:IEEE80211_CHAN_5GHZ|IEEE80211_CHAN_OFDM;
        if(!(nvm.channels[i]&8) || nvm.channels[i]&16)channel.ic_flags|=IEEE80211_CHAN_PASSIVE;
    }
    return Error::None;
}
// A failed attach detaches the transport and the controller, so the registry
// loses every stage property. Leave the key ones in the kernel log.
struct AttachFailureRecord {
    char summary[400]={};
    char tables[400]="no error table";
    char packets[16*12+32]={};
    bool valid=false;
};
static void captureAttachFailure(const char *step,MldTransport *transport,IOService *controller,AttachFailureRecord &out) {
    auto text=[](IOService *s,const char *key)->const char *{
        auto *v=s?OSDynamicCast(OSString,s->getProperty(key)):nullptr;return v?v->getCStringNoCopy():"-";};
    auto number=[](IOService *s,const char *key)->unsigned long long{
        auto *v=s?OSDynamicCast(OSNumber,s->getProperty(key)):nullptr;return v?v->unsigned64BitValue():~0ULL;};
    snprintf(out.summary,sizeof(out.summary),"failure at %s: Stage=%s BlockedAt=%s PNVMStatus=0x%llx LastFirmwareCommand=0x%llx LastFirmwareCommandError=%llu LastRuntimeFault=%llu ReplyMismatch=0x%08x ErrorCause=0x%08x ErrorHwCause=0x%08x",
             step,text(transport,"Stage"),text(transport,"BlockedAt"),number(transport,"PNVMStatus"),
             number(controller,"LastFirmwareCommand"),number(controller,"LastFirmwareCommandError"),number(controller,"LastRuntimeFault"),
             transport?transport->replyMismatch:0,transport?transport->errorCause:0,transport?transport->errorHwCause:0);
    IOLog("BigSurfWiFi: %s\n",out.summary);
    snprintf(out.tables,sizeof(out.tables),"no error table");
    uint32_t u[16]={},l[16]={};
    if(transport && (transport->errorCause|transport->errorHwCause) &&
       transport->readErrorTable(true,u) && transport->readErrorTable(false,l))
        snprintf(out.tables,sizeof(out.tables),"UMAC valid=0x%x id=0x%08x blink2=0x%08x ilink1=0x%08x data1=0x%08x data2=0x%08x data3=0x%08x; "
                 "LMAC valid=0x%x id=0x%08x trm0=0x%08x trm1=0x%08x blink2=0x%08x ilink1=0x%08x data1=0x%08x data2=0x%08x data3=0x%08x",
                 u[0],u[1],u[3],u[4],u[6],u[7],u[8],l[0],l[1],l[2],l[3],l[4],l[5],l[7],l[8],l[9]);
    IOLog("BigSurfWiFi: %s\n",out.tables);
    // The PCI nub outlives the failed driver, so the summary stays readable.
    out.packets[0]='\0';
    if(transport) {
        const unsigned count=transport->recentCount,shown=count<16?count:16;
        size_t used=snprintf(out.packets,sizeof(out.packets),"%u:",count);
        for(unsigned i=count-shown;i<count && used<sizeof(out.packets);++i)
            used+=snprintf(out.packets+used,sizeof(out.packets)-used," %08x",transport->recentPackets[i%16]);
    }
    IOLog("BigSurfWiFi: recent packets %s\n",out.packets);
    out.valid=true;
}
static void publishAttachFailure(const AttachFailureRecord &record,IOService *controller,bool runtime=false) {
    if(!record.valid)return;
    if(auto *provider=controller?controller->getProvider():nullptr) {
        provider->setProperty(runtime?"BigSurfWiFiRuntimeFailure":"BigSurfWiFiAttachFailure",record.summary);
        provider->setProperty("BigSurfWiFiErrorTables",record.tables);
        provider->setProperty("BigSurfWiFiRecentPackets",record.packets);
    }
}
static void publishAttachInitRetry(const AttachFailureRecord &record,IOService *controller) {
    if(!record.valid)return;
    if(auto *provider=controller?controller->getProvider():nullptr) {
        provider->setProperty("BigSurfWiFiAttachInitFailure",record.summary);
        provider->setProperty("BigSurfWiFiAttachInitErrorTables",record.tables);
    }
}
static void logAttachFailure(const char *step,MldTransport *transport,IOService *controller,bool runtime=false) {
    AttachFailureRecord record;
    captureAttachFailure(step,transport,controller,record);
    publishAttachFailure(record,controller,runtime);
}
// Linux iwl_op_mode_mld_start (mld/mld.c:433-437) and iwl_mld_load_fw /
// iwl_mld_run_fw_init_sequence (mld/fw.c:272-352) retry the whole init sequence
// (start -> ALIVE -> PNVM -> INIT_EXTENDED_CFG -> PHY_CFG -> INIT_COMPLETE) up
// to NUM_FW_LOAD_RETRIES (3) times with iwl_mld_stop_fw between attempts (#870).
// Departure from Linux iwl_trans_stop_device (iwl-trans.c:636-652), where
// clearing STATUS_RESET_PENDING under wiphy_lock drops an in-flight restart
// worker so the next load_fw is an ordinary start: here a TOP_FATAL_ERR seen
// during attach retains its WifiResetTransaction for the next attempt (#528).
bool ItlMld::attachFirmware() {
    struct Attempt {
        ItlMld *self;const char *step="start-firmware";bool retryable=true,stopped=true,firstPhyPublished=false;
        AttachFailureRecord lastPhyFailure;
        explicit Attempt(ItlMld *owner):self(owner){}
        bool boot() {
            step="start-firmware";retryable=true;
            if(self->transport->hasPendingTopResetRequest() && !self->transport->waitTopResetPeer(5000)) {
                step="wait-top-reset-peer";
                retryable=!self->transport->topResetFailed();
                return false;
            }
            if(!self->transport->startFirmwareOnce()) {
                // Linux iwl_op_mode_mld_start retries any load error
                // (mld/mld.c:433-437). Only an allocation failure, a bad image,
                // a gone device or a terminal peer transaction ends the retry.
                // An acknowledged ACPI Abort leaves the next local boot eligible.
                self->transport->finishTopReset(false);
                const auto error=self->transport->firmwareStartError();
                retryable=!self->transport->topResetFailed() && error!=Error::NoMemory && error!=Error::Invalid && error!=Error::DeviceGone;
                return false;
            }
            step="initialize-phy";
            const auto result=self->initializePhy();
            if(result==Error::None) {
                const bool wifiReady=self->transport->finishTopReset(true);
                if(!wifiReady)retryable=!self->transport->topResetFailed();
                return wifiReady;
            }
            captureAttachFailure("initialize-phy",self->transport,self->controller,lastPhyFailure);
            if(!firstPhyPublished){firstPhyPublished=true;publishAttachInitRetry(lastPhyFailure,self->controller);}
            self->transport->finishTopReset(false);
            retryable=!self->transport->topResetFailed() && (result==Error::Firmware || result==Error::Timeout);
            return false;
        }
        bool stop(){stopped=self->transport->stopAndQuiesce();return stopped && retryable;}
        bool present(){return self->transport->devicePresent();}
    } attempt{this};
    transport->beginFirmwareStart();
    const bool started=be201::startWithRetry(attempt,transport->firmwareStartCounters());
    transport->finishFirmwareStart();
    if(started)return true;
    transport->abandonTopResetAttempt();
    if(attempt.step[0]=='i' && attempt.lastPhyFailure.valid)publishAttachFailure(attempt.lastPhyFailure,controller);
    else logAttachFailure(attempt.step,transport,controller);
    return false;
}
bool ItlMld::attach(IOEthernetController *owner,IOPCIDevice *pci,IOWorkLoop *workloop,OSDictionary *properties) {
    if(!OSObject::init())return false;
    controller=owner;loop=workloop;
    // Native EFI/ACPI reads are guarded to the audited kernel ABI and complete
    // before any WiFi firmware/DMA activation.
    if(!loadBiosConfiguration(pci,owner,biosPower,biosSar,biosPpag,antennaVendorApproved))return false;
    transport=new MldTransport;
    if(!transport || !transport->openDevice(pci,workloop,this,properties)){logAttachFailure("open-device",transport,owner);return false;}
    if(!transport->attach(owner)){logAttachFailure("transport-attach",transport,owner);detach();return false;}
    transport->setProperty("IOClass","MldTransport");
    if(!attachFirmware()){detach();return false;}
    nonCdb=transport->getProperty("RfIdCdb")==kOSBooleanFalse;
    const auto &limits=transport->resourceLimits();
    if(!resources.reserveLink(legacyLink,0,0,limits) || !resources.reserveStation(legacyLink,limits)){detach();return false;}
    if(loadNvm()!=Error::None){logAttachFailure("load-nvm",transport,owner);detach();return false;}
    IOLog("BigSurfWiFi: firmware started, PHY initialized and NVM loaded\n");
    if(!transport->stopAndQuiesce()){logAttachFailure("stop-and-quiesce",transport,owner);detach();return false;}
    stateTimer=IOTimerEventSource::timerEventSource(this,stateAction);
    txTimer=IOTimerEventSource::timerEventSource(this,txAction);
    watchdogTimer=IOTimerEventSource::timerEventSource(this,watchdogAction);
    roamTimer=IOTimerEventSource::timerEventSource(this,roamAction);
    if(!stateTimer || !txTimer || !watchdogTimer || !roamTimer){detach();return false;}
    stateAdded=loop->addEventSource(stateTimer)==kIOReturnSuccess;
    txAdded=loop->addEventSource(txTimer)==kIOReturnSuccess;
    watchdogAdded=loop->addEventSource(watchdogTimer)==kIOReturnSuccess;
    roamAdded=loop->addEventSource(roamTimer)==kIOReturnSuccess;
    if(!stateAdded || !txAdded || !watchdogAdded || !roamAdded){detach();return false;}
    radio.ic_softc=this;radio.ic_phytype=IEEE80211_T_OFDM;radio.ic_opmode=IEEE80211_M_STA;radio.ic_state=IEEE80211_S_INIT;
    radio.ic_caps=IEEE80211_C_RSN|IEEE80211_C_SCANALL|IEEE80211_C_SCANALLBAND|IEEE80211_C_SHSLOT|IEEE80211_C_SHPREAMBLE;
    // Initial station path negotiates legacy 20MHz. No fabricated HT/EHT/MLO capability.
    radio.ic_sup_rates[IEEE80211_MODE_11A]=ieee80211_std_rateset_11a;
    radio.ic_sup_rates[IEEE80211_MODE_11B]=ieee80211_std_rateset_11b;
    radio.ic_sup_rates[IEEE80211_MODE_11G]=ieee80211_std_rateset_11g;
    radio.ic_max_rssi=100;radio.ic_ibss_chan=&radio.ic_channels[1];
    auto *ifp=&radio.ic_if;ifp->if_softc=this;ifp->if_flags=IFF_BROADCAST|IFF_SIMPLEX|IFF_MULTICAST;
    strlcpy(ifp->if_xname,"BigSurfWiFi",sizeof(ifp->if_xname));ifp->if_start=startOutput;
    if_attach(ifp);ieee80211_ifattach(ifp,owner);ieee80211_media_init(ifp);
    stackNewState=radio.ic_newstate;radio.ic_newstate=newState;
    // Firmware owns CCMP traffic keys and TX nonces. Authentication still uses
    // the legacy stack until the external management/EAPOL adapter is complete.
    radio.ic_set_key=setKey;radio.ic_delete_key=deleteKey;
    controller->setProperty("RoamInPlace",roamInPlaceCount,32);controller->setProperty("RoamRestarts",roamRestartCount,32);
    // The scan counters exist from attach, so a registry read tells zero
    // from a build without the counter.
    publishConnectedScans();
    controller->setProperty("ScanAbortCount",scanAborts,32);
    controller->setProperty("ScanAbortDisconnectCount",scanDisconnectAborts,32);
    controller->setProperty("ScanEndedUnreportedCount",scanUnreported,32);
    controller->setProperty("ScanFrameDropsTotal",scanFrameDrops,32);
    controller->setProperty("ScanMildCount",scanTypeCounts[2],32);controller->setProperty("ScanFragmentedCount",scanTypeCounts[3],32);
    publishPowerSave();
    attached=true;return true;
}
// Publishes "FirmwarePowerSave" on the IOEthernetController when the derived
// mode changes. Caller holds the controller command gate.
void ItlMld::publishPowerSave() {
    if(!controller)return;
    const char *mode=wire::firmwarePowerSave(powerConfigured,sleeping,
        transport && transport->dmaQuarantined(),devicePowerFlags,activeMacPower);
    if(publishedPowerSave && !strcmp(publishedPowerSave,mode))return;
    publishedPowerSave=mode;
    controller->setProperty("FirmwarePowerSave",mode);
}
// The controller gate serializes startup and recovery. Record each BIOS command
// at completion with its firmware generation so later MCC traffic cannot hide replay.
Error ItlMld::configureRuntime() {
    const auto epoch = transport->generation();
    BiosPolicyCommands policyTrace(epoch);
    const auto sendPolicy = [this, epoch, &policyTrace](CommandId id, Bytes payload, uint8_t fallback = 99) {
        // iwl_trans_pcie_send_hcmd_sync gives firmware two seconds to acknowledge.
        const auto result = command(id, payload.data, payload.size, fallback, 2000);
        const auto wire = wireCommand(id);
        const unsigned wireId = unsigned(wire.group) << 8 | wire.opcode;
        policyTrace.append(wireId, payload.size, result);
        controller->setProperty("BiosPolicyCommands", policyTrace.text);
        IOLog("BigSurfWiFi: BIOS command generation=%llu id=0x%04x bytes=%zu result=%u\n",
              epoch, wireId, payload.size, unsigned(result));
        return result;
    };
    powerConfigured=false;
    // Linux iwl_fw_disable_dbg_asserts ignores the result; so does activation.
    // The outcome is only recorded.
    const auto debug=wire::disableDebugAsserts();
    controller->setProperty("DebugAssertsDisabled",command(DebugConfiguration,&debug,sizeof(debug))==Error::None);
    Error result=command({0,0x98},&nvm.txChains,4);
    const uint32_t coex[2]={1,17};if(result==Error::None)result=command({0,0x9b},coex,sizeof(coex));
    const uint32_t latency[2]={10,12000};if(result==Error::None)result=command({2,1},latency,sizeof(latency));
    // Linux sends an empty threshold table when no thermal-zone trips are
    // configured. Do not invent BIOS cooling limits or temperature thresholds.
    const uint32_t temperatureThresholds[5]={};
    if(result==Error::None)result=command(TemperatureThresholds,temperatureThresholds,sizeof(temperatureThresholds));
    uint8_t ctdp[12]={};
    if(!biosPower.command(0,ctdp))return Error::Invalid;
    if(result==Error::None)result=sendPolicy(CtdpConfiguration,{ctdp,sizeof(ctdp)});
    const uint32_t scanConfiguration[3]={0,nvm.txChains,nvm.rxChains};
    if(result==Error::None)result=command(ScanConfiguration,scanConfiguration,sizeof(scanConfiguration));
    const auto devicePower=wire::devicePower();
    if(result==Error::None)result=command({0,0x77},&devicePower,sizeof(devicePower));
    if(result==Error::None)devicePowerFlags=devicePower.flags;
    if(result!=Error::None)return result;
    // iwl_mld_config_fw applies PPAG, SAR, SGOM, then WTAS. SGOM still
    // applies when the base profile is disabled. Only WTAS is best effort.
    const auto &caps = transport->antennaCapabilities();
    result = biosPpag.configure(antennaVendorApproved, caps.ppagAcpi, caps.ppagUefi, sendPolicy);
    if (result != Error::None) return result;
    result=biosSar.configure(sendPolicy);
    if(result!=Error::None)return result;
    if (biosSar.sgomEnabled) {
        // MLD submits the fixed layout even without a version TLV. The
        // transport uses this c107 v2 fallback only for its local lookup.
        result = sendPolicy(SarOffsetMapping, {biosSar.sgomCommand, sizeof(biosSar.sgomCommand)}, 2);
        if (result != Error::None) return result;
    }
    if (caps.tas) {
        BiosTas tas;
        loadBiosTas(controller, biosPower.lockStatus, tas);
        tas.configure(antennaVendorApproved, sendPolicy);
    }
    result=queryMcc(uint16_t('Z'<<8|'Z'),static_cast<uint8_t>(MccSource::GetCurrent));
    if(result!=Error::None)return result;
    if(mccRestart.valid) {
        // Linux iwl_mld_init_mcc / iwl_mld_apply_last_mcc (mld/mcc.c:196-240)
        // advertises location support with GetCurrent before reapplying the
        // prior MCC/source on restart. Never replay old key/TX/scan requests.
        if((supplicantChannel.bound() && mccRestart.generation==supplicantChannel.generation()) ||
           (!supplicantChannel.bound() && mccRestart.generation==0)) {
            result=queryMcc(mccRestart.target.mcc,mccRestart.target.source);
            if(result!=Error::None)return result;
        }
        mccRestart.reset();
    }
    if((result=mac(1,false))!=Error::None)return result;
    result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Add);
    // Linux add_interface: MAC ADD, LINK ADD, then the MAC power table, so the
    // firmware has the station's power state before any link activation.
    if(result==Error::None) {
        const auto macPower=wire::stationMacPower(resources.macId);
        result=command(MacPowerTable,&macPower,sizeof(macPower));
        if(result==Error::None){activeMacPower=macPower;powerConfigured=true;publishPowerSave();}
    }
    if(result==Error::None)result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Open);
    mccWork.starting=false;
    publishOwnership(false);
    return result;
}
Error ItlMld::queryMcc(uint16_t country,uint8_t source,bool refresh) {
    const auto epoch=transport->generation();
    if(!mccWork.bind(epoch) || mccWork.querying)return Error::NotReady;
    mccWork.valid=false;
    controller->setProperty("MccPolicyValid",false);
    if(!mccVersions(transport->commandVersions()))return Error::Unsupported;
    uint8_t request[28]={};put16(request,country);request[2]=source;
    // Private response storage: other inline notifications may use response[].
    uint8_t reply[24+4*MccResponse::MaxFirmwareChannels]={};size_t size=sizeof(reply);
    mccWork.querying=true;
    const auto result=transport->send(MccUpdate,{request,sizeof(request)},reply,size);
    if(!mccWork.accepting || mccWork.epoch!=epoch)return Error::NotReady;
    mccWork.querying=false;
    if(transport->generation()!=epoch){mccWork.invalid=true;return Error::NotReady;}
    if(result!=Error::None)return result;
    MccResponse profile;MccEffectivePolicy policy;MccChannel base[51]={};
    const unsigned count=nvm.count<51?nvm.count:51;
    for(unsigned i=0;i<count;++i)base[i]={static_cast<uint8_t>(channelNumbers[i]),static_cast<uint8_t>(nvm.channels[i])};
    if(mccWork.invalid || !profile.parse({reply,size}) || !policy.refresh(base,count,profile))return Error::Firmware;
    // Startup/replay installs the returned map. A CHUB refresh replaces it only
    // when firmware reports a changed profile, as Linux mld/mcc.c:113-118 and
    // :303-308 call regulatory_set_wiphy_regd only for NEW_CHAN_PROFILE/ILLEGAL.
    const bool replace=!refresh || profile.meaning==MccResponse::Meaning::Changed;
    if(replace) {
        // Publish only a complete, validated candidate, rebuilt from immutable
        // NVM in place: node channel pointers observe the new flags at once.
        for(unsigned i=0;i<51;++i)radio.ic_channels[channelNumbers[i]]={};
        auto apply=[&](const EffectiveChannel *channels,unsigned length) {
            for(unsigned i=0;i<length;++i) {
                const auto &effective=channels[i];if(!effective.enabled)continue;
                const unsigned number=effective.number;auto &channel=radio.ic_channels[number];
                channel.ic_freq=static_cast<uint16_t>(number<=14?(number==14?2484:2407+number*5):5000+number*5);
                channel.ic_flags=number<=14?IEEE80211_CHAN_2GHZ|IEEE80211_CHAN_CCK|IEEE80211_CHAN_OFDM:IEEE80211_CHAN_5GHZ|IEEE80211_CHAN_OFDM;
                if(effective.passive)channel.ic_flags|=IEEE80211_CHAN_PASSIVE;
            }
        };
        apply(policy.band2G,policy.count2G);apply(policy.band5G,policy.count5G);
        // Last applied MCC map, in firmware/NVM order (LE32 entries). Keep
        // the map that scans actually use, not an unchanged refresh response.
        controller->setProperty("MccChannelFlags",profile.channelFlags,
            static_cast<unsigned>(profile.channelCount*sizeof(profile.channelFlags[0])));
        controller->setProperty("MccPolicySequence",++mccPolicySequence,32);
        // Linux builds the regdomain's HT40/80 MHz rules from this response
        // (iwl_nvm_get_regdom_bw_flags); keep them for chandef selection.
        regulatoryWidths.apply(profile.channelFlags,profile.channelCount,profile.capabilities,profile.mcc,
            transport->commandVersions().notification(wireCommand(MccUpdate)));
        controller->setProperty("MccPuncturing",regulatoryWidths.puncturing());
        ieee80211_channel_init(&radio.ic_if);
        // #90: what this map would allow beyond VHT80 (nothing uses it yet).
        const auto wide=ht::wideReport(profile.channelFlags,profile.channelCount,profile.capabilities);
        controller->setProperty("MccAllow160",wide.allow160);controller->setProperty("MccAllow320",wide.allow320);
        controller->setProperty("Mcc11axDisabled",wide.no11ax);controller->setProperty("Mcc11beDisabled",wide.no11be);
        controller->setProperty("Mcc160Channels",wide.channels160,8);
        controller->setProperty("Mcc6GhzValid",wide.sixValid,8);controller->setProperty("Mcc6GhzActive",wide.sixActive,8);
        controller->setProperty("Mcc6GhzVlp",wide.sixVlp,8);controller->setProperty("Mcc6GhzAfc",wide.sixAfc,8);
        // #672 the 6 GHz channels scans use: NVM and map both valid, and HE
        // (SKU 11ax) on the band; PSC channels among them.
        sixBand.mcc(nvm.channels,nvm.count,profile.channelFlags,profile.channelCount,nvm.sku);
        six::channelTable(sixBand,sixChannels,IEEE80211_CHAN_5GHZ|IEEE80211_CHAN_OFDM,IEEE80211_CHAN_PASSIVE);
        controller->setProperty("Band6GhzChannels",sixBand.enabledCount(),8);
        controller->setProperty("Band6GhzPsc",sixBand.pscCount(),8);
    }
    // Linux records the responding source (mcc.c:139) whether or not the map
    // changed; the duplicate-CHUB rule compares against this response.
    mccWork.applied={profile.mcc,profile.source,ChubAction::RequestUpdate};
    mccWork.valid=true;
    controller->setProperty("MccPolicyValid",!mccWork.blocked());
    controller->setProperty("MccLastQueryReplacedMap",replace);
    controller->setProperty("MccCountry",profile.mcc,16);
    controller->setProperty("MccSource",profile.source,8);
    controller->setProperty("MccStatus",profile.status,32);
    controller->setProperty("MccMeaning",static_cast<unsigned>(profile.meaning),8);
    controller->setProperty("MccCapabilities",profile.capabilities,32);
    controller->setProperty("MccElapsed",profile.elapsed,16);
    controller->setProperty("MccGeographicInfo",profile.geographicInfo,16);
    controller->setProperty("MccChannelCount",profile.channelCount,32);
    return Error::None;
}
void ItlMld::queueMcc(Bytes bytes) {
    if(!mccWork.bind(transport->generation()))return;
    ChubUpdate update;
    if(!update.parse(bytes,transport->commandVersions().notification(MccChubNotification),
                     externalAssociation.associated() || radio.ic_state==IEEE80211_S_RUN))mccWork.invalid=true;
    else if(update.action==ChubAction::IgnoreAssociatedWifi)return;
    else if(mccWork.valid && !mccWork.pending && !mccWork.querying && !mccWork.invalid &&
            update.mcc==mccWork.applied.mcc && update.source==mccWork.applied.source) {
        // Linux mld/mcc.c queries and updates the regdomain only when the
        // response reports a changed profile; it never restarts firmware. A
        // notification repeating the applied country/source changes nothing.
        // Treating it as new reset every firmware start in a loop (kit075).
        controller->setProperty("MccDuplicateChubCount",++mccDuplicateChubs,32);
        return;
    }
    else {mccWork.latest=update;mccWork.pending=true;}
    controller->setProperty("MccLastChubCountry",update.mcc,16);
    controller->setProperty("MccLastChubSource",update.source,8);
    // Never send or stop firmware here: notification can be on send/wait's
    // stack. Like Linux (mcc.c:279-309, an async wiphy-work handler), the
    // applied map stays in force until the deferred query answers; scans,
    // exchanges and traffic continue. Only an invalid CHUB closes the gate.
    controller->setProperty("MccPolicyValid",!mccWork.blocked());
    controller->setProperty("MccRefreshPending",mccWork.pending);
    if(enabled && watchdogTimer){watchdogIdleCadence=false;watchdogTimer->setTimeoutMS(0);}
}
void ItlMld::regulatoryDisconnect() {
    controller->setProperty("MccPolicyValid",false);
    if(supplicantChannel.bound()) {
        BSSupplicantDisconnected loss={};loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;
        loss.reason=BS_SUPPLICANT_REGULATORY_REASON;
        const bool selected=externalAuth.selected();
        if(selected)memcpy(loss.peer,externalAuth.request().bssid,6);
        connectionLost(loss,selected?externalAuth.request().frequency:0);
    } else disable();
}
void ItlMld::serviceMcc() {
    if(!mccWork.accepting || (!mccWork.pending && !mccWork.invalid))return;
    // Only the outermost deferred boundary queries: never inside a key/EAPOL/
    // transport helper or a running query. The watchdog retries afterwards.
    if(supplicantOperations || mccWork.querying)return;
    if(mccWork.epoch!=transport->generation()){regulatoryDisconnect();return;}
    if(mccWork.invalid){fail(Error::Unsupported);return;}
    const auto update=mccWork.latest;
    mccWork.pending=false; // a newer inline update must survive this query
    controller->setProperty("MccRefreshPending",false);
    if(mccWork.valid && update.mcc==mccWork.applied.mcc && update.source==mccWork.applied.source) {
        // The CHUB raced the query that has since applied the same country.
        controller->setProperty("MccDuplicateChubCount",++mccDuplicateChubs,32);
        return;
    }
    const auto result=queryMcc(update.mcc,update.source,true);
    if(!mccWork.accepting || !enabled)return; // an inline fault already tore down this epoch
    if(result!=Error::None){mccWork.invalid=true;fail(result);return;}
    // cfg80211 then disconnects only an interface whose operating channel is
    // no longer usable; a passive-only change keeps the link. A newer pending
    // CHUB is queried on the next pass; the applied map is coherent meanwhile.
    const auto *channel=radio.ic_bss?radio.ic_bss->ni_chan:nullptr;
    const bool operating=legacyLink.queuesReady || (supplicantChannel.bound() && externalAuth.selected());
    if(ml.selected && externalAssociation.associated() && !mccWork.interrupted) {
        if(policyBlocked())return;
        const auto generation=supplicantChannel.generation();
        const bool usable=applyMlRegulatory();
        if(!enabled || lossPending || generation!=supplicantChannel.generation())return;
        if(!usable){regulatoryDisconnect();return;}
        channel=radio.ic_bss->ni_chan;
    }
    if(mccWork.interrupted || (operating && (!channel || !channel->ic_flags))) {
        regulatoryDisconnect();return;
    }
    // An in-flight scan continues, as Linux does across a regdomain update.
    // New scans/auth use the new map and receive() drops scan results from a
    // newly disabled channel, so upstream cannot select a BSS there.
    if(scanQueued || mccWork.stateDeferred){mccWork.stateDeferred=false;stateTimer->setTimeoutMS(0);}
    if(authorized())txTimer->setTimeoutMS(0);
}
Error ItlMld::activateRuntime(bool recoverable) {
    SupplicantOperation operation(this);
    // Between powerDown and powerUp the device may lose power and its memory
    // is copied into the hibernation image: no firmware start or DMA mapping.
    if(sleeping)return Error::NotReady;
    // Owner OFF intent blocks every firmware start: scan, authentication,
    // interface enable and legacy controls. Only an explicit owner ON clears it.
    if(radioPower.off())return Error::NotReady;
    if(transport && transport->consumeThermalFault()){fail(Error::Thermal);return Error::Thermal;}
    if(thermalHoldoff.blocked(monotonicMilliseconds()))return Error::Busy;
    controller->setProperty("ThermalHoldoff",false);
    if(lossPending)return Error::NotReady;
    if(enabled)return Error::None;
    if(!attached)return Error::NotReady;
    mccWork.reset(true);
    // A firmware or time-out fault while starting firmware for the bound
    // owner's scan/authentication is spent from the same bounded recovery
    // budget as a runtime fault, as Linux reloads after a failed start or a
    // NIC error. One such fault on the first command after a fresh ALIVE
    // (BE201 c107, 25G241: TOP_FATAL_ERR 0x02000028 + UMAC assert on
    // INIT_EXTENDED_CFG) must not end the lease. Owner radio ON keeps its
    // synchronous FAILED result.
    startRecoverable=recoverable;
    if(!startRuntimeFirmware(*transport, *controller)){
        transport->finishTopReset(false);
        const auto error=transport->firmwareStartError();
        // A busy Bluetooth peer leaves the original TOP fatal pending. Spend
        // the firmware recovery budget on that fault and retain Busy for the
        // caller that tried to start the radio.
        const bool deferred=recoverable && error==Error::Busy && transport->hasPendingTopResetRequest();
        fail(deferred?Error::Firmware:error);startRecoverable=false;return error;
    }
    Error result=initializePhy();if(result==Error::None)result=loadNvm();
    if(result==Error::None)result=configureRuntime();
    const bool wifiReady=transport->finishTopReset(result==Error::None);
    if(result==Error::None && !wifiReady)result=transport->topResetFailed()?Error::NotReady:Error::Firmware;
    if(result!=Error::None){fail(result);startRecoverable=false;return result;}
    startRecoverable=false;enabled=true;radio.ic_if.if_flags|=IFF_UP|IFF_RUNNING;
    if(restartAfterFault){restartAfterFault=false;controller->setProperty("RecoveryState","runtime-restarted-port-closed");}
    watchdogTicks=0;watchdogIdleCadence=false;armWatchdog();
    return Error::None;
}
Error ItlMld::enable() {
    if(enabled)return Error::None;
    const auto result=activateRuntime();if(result!=Error::None)return result;
    return newState(&radio,IEEE80211_S_SCAN,-1)==0?Error::None:Error::Firmware;
}
Error ItlMld::requestTopReset() {
    return executeItlMldTopReset(*this,monotonicMilliseconds);
}
bool ItlMld::bindSupplicant(const void *owner) {
    if(supplicantChannel.bound())return false;
    if(!disable())return false;
    if(!supplicantChannel.bind(owner))return false;
    recoveryBudget.reset();roamCandidates.reset();roamPreviousValid=false;
    // Binding confirmed a stop above. Retained OFF intent is kept; an earlier
    // failed transition is history for the new lease, not a current fault.
    radioPower.succeeded();
    bzero(radio.ic_psk,sizeof(radio.ic_psk));radio.ic_flags&=~IEEE80211_F_PSK;
    controller->setLinkStatus(kIONetworkLinkValid);
    controller->setProperty("SupplicantBound",true);
    return true;
}
void ItlMld::unbindSupplicant(const void *owner) {
    if(!supplicantChannel.owns(owner))return;
    disable();supplicantChannel.unbind(owner);
    controller->setProperty("SupplicantBound",false);
}
Error ItlMld::scanSupplicant(const BSSupplicantScan *request,const BSMlProbeTarget *probe) {
    SupplicantOperation operation(this);
    if(!supplicantChannel.bound())return Error::NotReady;
    if(scanning || scanQueued || lossPending)return Error::Busy;
    // mac80211 refuses a scan only while authentication/association is in
    // flight. Once associated, firmware scans with the link active (Linux
    // iwl_mld_get_scan_type: WILD) and the station, keys and port stay as is.
    const bool connected=externalAuth.selected();
    if(connected && (!enabled || !legacyLink.queuesReady || !externalAssociation.associated() ||
                     radio.ic_state!=IEEE80211_S_RUN || !radio.ic_bss))return Error::Busy;
    BSSupplicantScan selection={};
    if(request)selection=*request;
    else selection.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(selection.lease),supplicantChannel.generation()};
    if(!SupplicantScan::valid(selection) || selection.lease.generation!=supplicantChannel.generation())return Error::Invalid;
    if(probe && !SupplicantScan::validTarget(selection,*probe))return Error::Invalid;
    supplicantScanDrops=0;
    // External ownership deliberately does not select a BSS or start the old
    // in-kernel supplicant when discovery completes.
    if(!connected){radio.ic_des_esslen=0;radio.ic_flags&=~IEEE80211_F_AUTO_JOIN;}
    if(!enabled){const auto result=activateRuntime(true);if(result!=Error::None)return result;}
    if(policyBlocked())return Error::Busy;
    for(unsigned i=0;i<selection.frequencyCount;++i) {
        bool permitted=SupplicantScan::sixGhzFrequency(selection.frequencies[i]) &&
                       sixBand.usable(six::channelOf(selection.frequencies[i])) &&
                       (!probe || !sixBand.channels[six::indexOf(six::channelOf(selection.frequencies[i]))].passive);
        for(unsigned j=0;j<51 && j<nvm.count;++j)
            if(radio.ic_channels[channelNumbers[j]].ic_flags &&
               SupplicantScan::frequency(channelNumbers[j])==selection.frequencies[i] &&
               (!probe || !(radio.ic_channels[channelNumbers[j]].ic_flags&IEEE80211_CHAN_PASSIVE)))permitted=true;
        if(!permitted)return Error::Invalid;
    }
    externalScan=selection;
    externalProbe=probe?*probe:BSMlProbeTarget{};
    if(connected) {
        // Never via newState: net80211 RUN->SCAN would tear down ic_bss. The
        // firmware scan is submitted directly and net80211 stays in RUN.
        const auto result=scan();
        if(result!=Error::None && result!=Error::Busy && result!=Error::Invalid)fail(result);
        return result;
    }
    return newState(&radio,IEEE80211_S_SCAN,-1)==0?Error::None:Error::Firmware;
}
#include "ItlMldBss.hpp"
#include "ItlMldEmlsr.hpp"
#include "ItlMldReconfiguration.hpp"
void ItlMld::selectCapabilities(ht::Link &link,Bytes ies,unsigned control,ht::Band band) {
    ht::Permission table[197];ht::Policy policy;
    channelPermissions(table,policy,band);
    link.select(ownCapabilities(),ies,control,table,policy);
    if(&link==&legacyLink.negotiation && band!=ht::Band::Ghz6 && control && control<=196) {
        const auto &permitted=table[control];
        const unsigned offset=link.bss.htOp.param&3,secondary=offset==1?control+4:offset==3 && control>4?control-4:0;
        controller->setProperty("LinkControlPermission",(permitted.enabled?1U:0U)|(permitted.plus?2U:0U)|(permitted.minus?4U:0U)|(permitted.eighty?8U:0U)|(permitted.oneSixty?16U:0U),32);
        controller->setProperty("LinkSecondaryEnabled",secondary && secondary<=196 && table[secondary].enabled);
    }
}
void ItlMld::negotiate(ieee80211_node *node,unsigned control,ht::Band band) {
    resources.qosSequence=0;
    selectCapabilities(legacyLink.negotiation,{node->ni_rsnie_tlv,node->ni_rsnie_tlv?node->ni_rsnie_tlv_len:0},control,band);
    publishNegotiation();
    // Why a width was or was not used: the AP's HT Operation
    // (secondary channel offset 1 above, 3 below, 0 none: what a
    // 20/40 coexistence fallback advertises) and our regulatory
    // permission on the control and secondary channels.
    const auto &bss=legacyLink.negotiation.bss;
    controller->setProperty("BssHtOperationParam",bss.htOp.present?bss.htOp.param:0xffU,32);
    controller->setProperty("BssHtOperationMode",bss.htOp.present?bss.htOp.mode:0xffffU,32);
    controller->setProperty("BssVhtChannelWidth",bss.vhtOp.present?bss.vhtOp.width:0xffU,32);
    // #669 CCFS0 | CCFS1 << 8 | HT operation CCFS2 << 16, and the AP's VHT capabilities.
    controller->setProperty("BssVhtCenters",bss.vhtOp.present?bss.vhtOp.center0|unsigned(bss.vhtOp.center1)<<8|
        ((unsigned(bss.htOp.mode)>>5)&0xffU)<<16:0xffffffffU,32);
    controller->setProperty("BssVhtCapabilities",bss.vhtCap.present?bss.vhtCap.info:0xffffffffU,32);
    // #90: what the BSS offers beyond VHT (HE and, #671, EHT are negotiated).
    controller->setProperty("BssHeWidths",bss.heCap.present?bss.heCap.widths:0xffU,32);
    controller->setProperty("BssHeRxMcs80",bss.heCap.present?bss.heCap.rxMcs80:0xffffU,32);
    controller->setProperty("BssHeRxMcs160",bss.heCap.present?bss.heCap.rxMcs160:0xffffU,32);
    controller->setProperty("BssHeOperation",bss.heOp.present?bss.heOp.params:0xffffffffU,32);
    controller->setProperty("BssEhtPhy0",bss.ehtCap.present?bss.ehtCap.phy[0]:0xffU,32);
    controller->setProperty("BssEhtWidth",bss.ehtOp.present && bss.ehtOp.info?bss.ehtOp.width:0xffU,32);
    // #671 CCFS0 | CCFS1 << 8 and the disabled subchannel bitmap.
    controller->setProperty("BssEhtCenters",bss.ehtOp.present && bss.ehtOp.info?bss.ehtOp.center0|unsigned(bss.ehtOp.center1)<<8:0xffffU,32);
    controller->setProperty("BssEhtPuncturing",bss.ehtOp.present?bss.ehtOp.punctured:0xffffU,32);
    // #673 the AP's 6 GHz Operation Information: primary | control << 8 |
    // CCFS0 << 16 | CCFS1 << 24 (control B0-1 width, B3-6 regulatory info).
    const auto &op=bss.heOp.sixGhz;
    controller->setProperty("Bss6GhzOperation",op.present?op.primary|unsigned(op.control)<<8|unsigned(op.center0)<<16|
        unsigned(op.center1)<<24:0xffffffffU,32);
}
bool ItlMld::nodeChannel(const ieee80211_node *node,unsigned &number,ht::Band &band) {
    number=0;band=ht::Band::Ghz24;if(!node || !node->ni_chan)return false;
    if(const unsigned sixNumber=six::numberOf(sixChannels,node->ni_chan)){number=sixNumber;band=ht::Band::Ghz6;return true;}
    number=ieee80211_chan2ieee(&radio,node->ni_chan);band=number<=14?ht::Band::Ghz24:ht::Band::Ghz5;
    return true;
}
Error ItlMld::transmitSupplicantAuth() {
    if(policyBlocked()){mccWork.interrupted=true;return Error::NotReady;}
    const auto frame=externalAuth.transmitFrame();
    if(!frame.data)return Error::NotReady;
    const auto result=management.transmit(frame,true,24);
    if(result==Error::None)ensureFastWatchdog();
    return result;
}
Error ItlMld::associateSupplicant(const BSSupplicantAssociate &request,const BSMlSetup *setup,uint16_t *refused) {
    SupplicantOperation operation(this);
    if(!supplicantChannel.bound() || !enabled || !legacyLink.queuesReady || !externalAuth.ready() || !radio.ic_bss)return Error::NotReady;
    if(policyBlocked() || scanning || management.pending() || externalAssociation.active())return Error::Busy;
    if(!SupplicantAssociation::valid(request) || bool(setup)!=ml.selected)return Error::Invalid;
    Bytes mle={};
    if(setup) {
        if(!ml.begin(*setup,request))return Error::Invalid;
        for(unsigned id=0;id<BS_ML_LINKS;++id) {
            if(id==ml.info.ap.id || !(setup->requested&(1U<<id)))continue;
            // nl80211 reports the failing candidate so the SME can exclude
            // that BSS on its next selection.
            if(refused)*refused=static_cast<uint16_t>(1U<<id);
            const auto &c=setup->links[id];
            const auto result=buildMlProfile(id,c,{setup->ies+c.offset,c.length},false,request);
            if(result!=Error::None)return result;
        }
        if(refused)*refused=static_cast<uint16_t>(1U<<ml.info.ap.id);
        if(!legacyLink.negotiation.request.ehtBytes().size)return Error::NoCandidate;
        mle=ml.requestElement();
        if(!mle.size)return Error::Invalid;
        if(refused)*refused=0;
    }
    // mac80211 sends a Reassociation Request when the SME names prev_bssid;
    // the Current AP is the BSS this lease's roam teardown left.
    const bool reassociate=request.flags&BS_SUPPLICANT_ASSOC_REASSOCIATE;
    if(reassociate && !roamPreviousValid)return Error::Invalid;
    uint16_t sequence=0;auto result=externalAuth.reserveManagement(request.cookie,sequence);
    if(result!=Error::None)return result;
    const auto *node=radio.ic_bss;
    // HT/VHT/HE/WMM elements this station adds (mac80211 ieee80211_add_ht_ie,
    // ieee80211_add_vht_ie, ieee80211_put_he_cap, ieee80211_add_wmm_info_ie)
    // for the chandef chosen at authentication. The supplicant offers only
    // open, RSN-CCMP and RSN-CCMP-PMF (SupplicantAssociation::valid), none of
    // them the WEP/TKIP that makes mac80211 limit the connection to legacy.
    const auto &elements=legacyLink.negotiation.request;
    result=externalAssociation.begin(request,externalAuth.request(),radio.ic_myaddr,
        {node->ni_rates.rs_rates,node->ni_rates.rs_nrates},node->ni_capinfo,sequence,
        elements.htBytes(),elements.vhtBytes(),elements.wmmBytes(),reassociate?roamPrevious:nullptr,elements.heBytes(),elements.ehtBytes(),elements.sixBytes(),elements.regConnBytes(),mle);
    if(result!=Error::None)return result;
    radio.ic_state=IEEE80211_S_ASSOC;radio.ic_mgt_timer=0;externalAuthTicks=30;ensureFastWatchdog();
    // mgd_prepare_tx also precedes the association request. SAE can outlast
    // the first 900 ms window; keep the medium for the exchange without
    // delaying the frame (the PHY is already on the AP channel).
    result=sessionAmple()?Error::None:protectSession(false);
    if(result==Error::None)result=management.transmit(externalAssociation.frame(),true,24);
    if(result==Error::None) {
        const auto sent=externalAssociation.elements();
        if(!supplicantChannel.push(BS_SUPPLICANT_EVENT_ASSOC_REQUEST_IES,sent.data,sent.size,request.frequency))result=Error::NoMemory;
    }
    if(result!=Error::None)fail(result);
    return result;
}
Error ItlMld::commitSupplicantAssociation(void *context,const SupplicantAssociation::Negotiated &negotiated) {
    auto *self=static_cast<ItlMld *>(context);auto *node=self->radio.ic_bss;
    if(!node)return Error::NotReady;
    if(self->ml.selected)self->ml.info.links[self->ml.info.ap.id].capabilities=negotiated.capabilities;
    node->ni_associd=negotiated.aid|0xc000;node->ni_capinfo=negotiated.capabilities;
    node->ni_rates.rs_nrates=negotiated.rateCount;memcpy(node->ni_rates.rs_rates,negotiated.rates,negotiated.rateCount);
    node->ni_txrate=0;node->ni_port_valid=0;self->legacyLink.signal.reset();
    node->ni_txseq=static_cast<uint16_t>((bigsurf::u16(self->externalAssociation.frame().data+22)>>4)+1);
    // The AP's response elements (beacon fallback for missing HT/VHT) set the
    // peer capabilities, EDCA and protection before STA/TLC/MAC/LINK.
    self->resources.qosSequence=0;
    self->legacyLink.negotiation.associate(self->ownCapabilities(),negotiated.elements);
    self->publishNegotiation();
    auto result=self->associate();
    if(result!=Error::None)return result;
    const bool secured=self->externalAssociation.request().security!=BS_SUPPLICANT_SECURITY_OPEN;
    if(secured)self->radio.ic_flags|=IEEE80211_F_RSNON;else self->radio.ic_flags&=~IEEE80211_F_RSNON;
    node->ni_rsncipher=node->ni_rsngroupcipher=secured?IEEE80211_CIPHER_CCMP:IEEE80211_CIPHER_NONE;
    self->externalSecurity.associate(self->ml.selected?self->resources.peer:node->ni_bssid,secured,
        self->externalAssociation.request().security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF?&self->legacyLink.integrityKeys:nullptr);
    if(self->ml.selected)self->externalSecurity.mlKeysReady(false);
    self->radio.ic_state=IEEE80211_S_RUN;self->externalAuthTicks=self->externalAssociation.txPending()?30:0;
    if(self->externalAuthTicks)self->ensureFastWatchdog();
    // No stack RUN callback, link-active notification or port authorization.
    return Error::None;
}
Error ItlMld::eapolSupplicant(const BSSupplicantEapol &request) {
    SupplicantOperation operation(this);
    if(esr.quiet!=MldLink::Invalid || esr.changing || policyBlocked() || !loop->inGate() || !supplicantChannel.bound() || !enabled || !legacyLink.queuesReady ||
       !externalAssociation.associated() || !radio.ic_bss || keys.faulted())return Error::NotReady;
    auto drained=drainSupplicantData();if(drained!=Error::None){fail(drained);return drained;}
    auto *node=radio.ic_bss;
    auto result=externalEapol.begin(request,ml.selected?resources.local:radio.ic_myaddr,ml.selected?resources.peer:node->ni_bssid,node->ni_txseq,
                                    keys.active(0,false));
    if(result!=Error::None)return result;
    ++node->ni_txseq;
    const auto generation=supplicantChannel.generation();
    // HIGH_PRI before authorization only (a rekey on an authorized port is
    // ordinary data, mld/tx.c:563-571).
    result=data.transmit(externalEapol.frame(),request.noEncrypt!=0,24,!authorized());
    if(result!=Error::None){fail(result);return result;}
    ensureFastWatchdog();
    // The transport RX loop is independent, but sink dispatch normally shares
    // this gate. Pump queued callbacks here, never under the transport lock.
    // No userspace callback runs until this external method returns. Completion
    // therefore precedes the supplicant's next key installation, including M4.
    result=externalEapol.wait([&](){return transport->dispatchPending();},
        [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
    if(result!=Error::None && generation==supplicantChannel.generation())fail(result);
    return result;
}
Error ItlMld::drainSupplicantData() {
    const auto generation=supplicantChannel.generation();
    const auto result=drainBoundary([&](){return data.pending()!=0;},[&](){return transport->dispatchPending();},
        [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
    return result;
}
Error ItlMld::beforeSupplicantKey(void *context) {
    auto *self=static_cast<ItlMld *>(context);
    const auto result=self->drainSupplicantData();if(result!=Error::None)return result;
    const auto generation=self->supplicantChannel.generation();
    const auto managementDrained=drainBoundary([&](){return self->management.pending()!=0;},[&](){return self->transport->dispatchPending();},
        [&](){return self->enabled && !self->policyBlocked() && generation==self->supplicantChannel.generation();},[](){IOSleep(1);});
    if(managementDrained!=Error::None)return managementDrained;
    // Deliver every MPDU held for block-ack reordering while the key that
    // decrypted it still owns the replay counter; a held frame released
    // after a PTK change would advance the new key's PN.
    self->releaseReorder();
    if(!self->enabled || self->policyBlocked() || generation!=self->supplicantChannel.generation())return Error::NotReady;
    if(!self->keyFence.begin() || !self->transport->suppressRxData(true) || !self->transport->dispatchPending())return Error::NotReady;
    return self->enabled && !self->policyBlocked() && generation==self->supplicantChannel.generation()?Error::None:Error::NotReady;
}
Error ItlMld::afterSupplicantKey(void *context) {
    auto *self=static_cast<ItlMld *>(context);const auto generation=self->supplicantChannel.generation();
    const auto bytes=self->keyFence.command();
    // Linux's stable RXQ sync v1 has no c107 TLV entry; WIDE_ID header is zero.
    auto result=self->command(RxQueueSync,bytes.data,bytes.size,1);
    if(result!=Error::None)return result;
    return drainBoundary([&](){return self->keyFence.pending();},[&](){return self->transport->dispatchPending();},
        [&](){return self->enabled && !self->policyBlocked() && generation==self->supplicantChannel.generation();},[](){IOSleep(1);});
}
Error ItlMld::keySupplicant(const BSSupplicantKey &request) {
    if(ml.selected)return request.action?Error::NotReady:Error::None;
    SupplicantOperation operation(this);
    if(!loop->inGate() || !supplicantChannel.bound())return Error::NotReady;
    // Stopped firmware has no regulatory policy (it is rebuilt at activation),
    // and upstream clears never-installed keys right after binding. Such a
    // removal sends nothing, so only installs and running-firmware removals
    // wait for policy. Rejecting it made the backend close its lease.
    if(policyBlocked() && (request.action || enabled))return Error::NotReady;
    const auto result=externalSecurity.key(request,keys,this,sendKey,beforeSupplicantKey,afterSupplicantKey);
    return finishKey(request,result);
}
Error ItlMld::mlKeySupplicant(const BSMlKey &request) {
    SupplicantOperation operation(this);
    if(!loop->inGate() || !supplicantChannel.bound() || !enabled || policyBlocked() ||
       !externalAssociation.associated() || !ml.selected || !legacyLink.stationAdded ||
       !(resources.active&legacyLink.specBit()) || esr.changing)return Error::NotReady;
    if(request.cookie!=ml.info.query.cookie || request.key.lease.generation!=ml.info.query.lease.generation ||
       request.key.lease.generation!=supplicantChannel.generation())return Error::Invalid;
    if(!request.key.group && !request.key.action && request.linkId==-1 && !request.reserved &&
       SupplicantSecurity::valid(request.key,true) && !memcmp(request.key.peer,resources.peer,6) && partner.added){
        const auto collapsed=changeEmlsr(false);
        if(collapsed!=Error::None)return collapsed;
    }
    const bool partnerKey=partner.stationAdded && request.linkId==partner.specId;
    const auto result=mlKeys.change(request,ml.info.accepted,legacyLink.specId,externalSecurity,keys,
        legacyLink.integrityKeys,this,sendKey,beforeSupplicantKey,afterSupplicantKey,
        partnerKey?&partner.groupKeys:nullptr,&partner.integrityKeys,&resources.pairwise,
        request.linkId>=0 && request.linkId<BS_ML_LINKS && (ml.awaitingKeys&(1U<<request.linkId)));
    const bool pendingGroup=request.key.group && request.linkId>=0 && request.linkId<BS_ML_LINKS &&
        (ml.awaitingKeys&(1U<<request.linkId));
    if(result!=Error::None && (!pendingGroup || keys.faulted()))externalSecurity.port(0,keys);
    if(ml.awaitingKeys && mlKeys.ready(ml.awaitingKeys))ml.awaitingKeys=0;
    externalSecurity.mlKeysReady(mlKeys.ready(ml.info.accepted&~ml.awaitingKeys));
    return finishKey(request.key,result);
}
Error ItlMld::finishKey(const BSSupplicantKey &request,Error result) {
    // Diagnostic: last key request and its result (no key material).
    controller->setProperty("LastKeyRequest",(request.action?1U:0U)|(request.group?2U:0U)|(static_cast<unsigned>(request.index)<<4),32);
    controller->setProperty("LastKeyResult",static_cast<unsigned>(result),32);
    if(result!=Error::None && keys.faulted())fail(result);
    const bool active=authorized();
    if(radio.ic_bss)radio.ic_bss->ni_port_valid=active?1:0;
    publishLink(active);
    if(active)txTimer->setTimeoutMS(0);
    return result;
}
Error ItlMld::portSupplicant(const BSSupplicantPort &request) {
    SupplicantOperation operation(this);
    if(!loop->inGate() || !supplicantChannel.bound())return Error::NotReady;
    if(request.reserved)return Error::Invalid;
    if(request.authorized && (policyBlocked() || (ml.selected && (!externalAssociation.associated() ||
       !mlKeys.ready(ml.info.accepted) || !keys.managementKey()))))return Error::NotReady;
    if(!request.authorized && partner.added && !policyBlocked()){
        const auto collapsed=changeEmlsr(false);
        if(collapsed!=Error::None)return collapsed;
    }
    const auto result=externalSecurity.port(request.authorized,keys);
    const bool active=authorized();
    // Linux mac80211.c:1924-1927: on ASSOC -> AUTHORIZED the TLC may use the
    // full negotiated bandwidth, not only 20 MHz.
    if(active && legacyLink.negotiation.associated && legacyLink.negotiation.peer.aggregation() && !legacyLink.negotiation.authorizedRates) {
        legacyLink.negotiation.authorizedRates=true;
        const auto rates=configureRates(legacyLink,radio.ic_bss);
        if(rates!=Error::None){fail(rates);return rates;}
    }
    if(radio.ic_bss)radio.ic_bss->ni_port_valid=active?1:0;
    publishLink(active);
    if(active)txTimer->setTimeoutMS(0);
    else {
        mbuf_t packet;while((packet=ifq_dequeue(&radio.ic_if.if_snd)))mbuf_freem(packet);
        if(data.pending() && !policyBlocked()) {const auto drained=drainSupplicantData();if(drained!=Error::None){fail(drained);return drained;}}
    }
    return result;
}
Error ItlMld::deauthenticateSupplicant(const BSSupplicantDeauthenticate &request) {
    SupplicantOperation operation(this);
    if(!loop->inGate() || !supplicantChannel.bound())return Error::NotReady;
    if(!SupplicantDisconnect::valid(request))return Error::Invalid;
    if(externalAuth.selected() && memcmp(request.peer,externalAuth.request().bssid,6))return Error::Invalid;
    // Explicit reset remains available under invalidation, but no deauth frame
    // or pending management packet may be submitted on an unverified channel.
    if(policyBlocked())return disable()?Error::None:Error::NotReady;
    // #92: mac80211 ieee80211_mgd_auth tears an association down for a new
    // authentication without a frame (ieee80211_set_disassoc tx=false). The
    // left BSS becomes the Current AP of the reassociation; an authorized
    // link stays up (roamHold) while the owner joins the next BSS.
    const bool roam=request.flags&BS_SUPPLICANT_DEAUTH_ROAM;
    if(roam && enabled && legacyLink.queuesReady && externalAssociation.associated() && radio.ic_bss) {
        roamTeardown=true;roamHold=authorized();
        memcpy(roamPrevious,externalAssociation.request().bssid,6);roamPreviousValid=true;
    }
    BSSupplicantPort closed={};const auto revoked=portSupplicant(closed);
    if(revoked!=Error::None){roamTeardown=roamHold=false;controller->setLinkStatus(kIONetworkLinkValid);return revoked;}
    // As upstream DISCONNECT aborts an ongoing scan before deauthenticating,
    // stop a connected scan first so the frame is not held off-channel. The
    // backend reports that scan aborted; disable() below ends its epoch.
    abortScan();
    if(!roam && enabled && legacyLink.queuesReady && externalAuth.ready() && radio.ic_bss) {
        const auto generation=supplicantChannel.generation();
        auto result=drainBoundary([&](){return management.pending()!=0;},[&](){return transport->dispatchPending();},
            [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
        // disable() below stops the firmware either way; an unreported earlier
        // frame is recorded, not escalated (it would spend the recovery budget).
        if(result==Error::Timeout){controller->setProperty("DeauthDrainTimeout","pending-management");disable();return Error::None;}
        if(result!=Error::None){fail(result);return result;}
        // Before association Linux mgd_prepare_tx keeps the medium for the
        // deauthentication too (it is skipped only once associated).
        if(!externalAssociation.associated() && !sessionAmple() && protectSession(false)!=Error::None)
            {disable();return Error::None;}
        // Authentication and association share this management sequence space.
        const auto seq=externalAssociation.associated()?radio.ic_bss->ni_txseq++:
            static_cast<uint16_t>((bigsurf::u16((externalAssociation.active()?externalAssociation.frame().data:externalAuth.request().frame)+22)>>4)+1);
        const bool protectedFrame=externalSecurity.managementProtected() && keys.managementKey();
        if(!externalDisconnect.begin(request,radio.ic_myaddr,radio.ic_bss->ni_bssid,seq,protectedFrame))return Error::Invalid;
        result=transmitRobust(externalDisconnect.frame(),protectedFrame);
        if(result==Error::None){
            ensureFastWatchdog();
            result=drainBoundary([&](){return externalDisconnect.pending();},[&](){return transport->dispatchPending();},
                [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
        }
        // A deauthentication without a TX report is still a completed local
        // disconnect: disable() stops the firmware and clears every key.
        if(result==Error::Timeout){controller->setProperty("DeauthDrainTimeout","deauthentication");disable();return Error::None;}
        if(result!=Error::None){fail(result);return result;}
    }
    // A roam keeps the firmware running (roamInPlace); a failed step falls
    // back to the firmware restart, which also clears whatever it left.
    if(roam && roamTeardown) {
        if(roamInPlace()==Error::None){controller->setProperty("RoamInPlace",++roamInPlaceCount,32);return Error::None;}
        controller->setProperty("RoamRestarts",++roamRestartCount,32);
    }
    disable();return Error::None;
}
Error ItlMld::transmitRobust(Bytes frame,bool protect) {
    if(ml.selected && protect) {
        // Port requests and BA replies carry the selected BSSID. Firmware
        // encrypts unicast robust frames with the MLD PTK before translation.
        if(frame.size<24 || frame.size>sizeof(txScratch))return Error::Invalid;
        memcpy(txScratch,frame.data,frame.size);
        memcpy(txScratch+4,resources.peer,6);memcpy(txScratch+10,resources.local,6);memcpy(txScratch+16,resources.peer,6);
        frame={txScratch,frame.size};
    }
    return management.transmit(frame,!protect,24);
}
Error ItlMld::managementSupplicant(const BSSupplicantManagement &request) {
    SupplicantOperation operation(this);
    if(esr.quiet!=MldLink::Invalid || esr.changing || policyBlocked() || !loop->inGate() || !supplicantChannel.bound() || !enabled || !legacyLink.queuesReady || !radio.ic_bss ||
       !externalAssociation.associated())return Error::NotReady;
    // Robust actions go out protected once PMF is negotiated (mac80211
    // ieee80211_tx_h_select_key); before the pairwise key there is nothing to send.
    const bool pmf=externalSecurity.managementProtected();
    if(pmf && !keys.managementKey())return Error::NotReady;
    const auto generation=supplicantChannel.generation();
    auto healthy=[&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();};
    auto result=drainBoundary([&](){return management.pending()!=0;},[&](){return transport->dispatchPending();},healthy,[](){IOSleep(1);});
    if(result!=Error::None){fail(result);return result;}
    auto *owner=partner.stationAdded && !memcmp(request.frame+16,partner.peer,6)?&partner:&legacyLink;
    if(ml.selected && !(resources.active&owner->specBit()))return Error::NotReady;
    result=externalManagement.begin(request,ml.selected?owner->local:radio.ic_myaddr,
        ml.selected?owner->peer:externalAssociation.request().bssid,
        ml.selected?ml.info.links[owner->specId].frequency:externalAssociation.request().frequency,radio.ic_bss->ni_txseq,pmf,keys.managementKey());
    if(result!=Error::None)return result;
    ++radio.ic_bss->ni_txseq;result=transmitRobust(externalManagement.frame(),externalManagement.protectedFrame());
    if(result==Error::None){
        ensureFastWatchdog();
        result=drainBoundary([&](){return externalManagement.pending();},
            [&](){return transport->dispatchPending();},healthy,[](){IOSleep(1);});
    }
    if(result!=Error::None)fail(result);return result;
}
Error ItlMld::radioSupplicant(const BSSupplicantRadio &request) {
    // Owner lease is already validated. This is an outer command-gate entry,
    // never nested in a key/EAPOL/transport helper, so teardown runs inline.
    if(!transport || !loop->inGate() || !supplicantChannel.bound())return Error::NotReady;
    if(!RadioPower::valid(request))return Error::Invalid;
    if(supplicantOperations || lossPending)return Error::Busy;
    if(transport->dmaQuarantined())return Error::NotReady;
    const auto previous=supplicantChannel.generation();
    auto stopRadio=[&]()->Error {
        // Like Linux mac80211 stop/iwl_mld_stop_fw: no deauthentication frame;
        // traffic closes, DMA stops, keys erase, then the new epoch is typed.
        radioPower.request(true);
        BSSupplicantDisconnected loss={};loss.source=BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF;
        loss.reason=BS_SUPPLICANT_RADIO_OFF_REASON;
        const bool selected=externalAuth.selected();
        if(selected)memcpy(loss.peer,externalAuth.request().bssid,6);
        const auto before=supplicantChannel.generation();
        connectionLost(loss,selected?externalAuth.request().frequency:0);
        const auto *event=supplicantChannel.front();
        if(lossPending || enabled || transport->dmaQuarantined() || supplicantChannel.generation()!=before+1 ||
           supplicantChannel.queued()!=1 || !event || event->kind!=BS_SUPPLICANT_EVENT_RADIO_OFF) {
            radioPower.failed(Error::Timeout);return Error::Timeout; // fatal ERROR already queued
        }
        radioPower.succeeded();return Error::None;
    };
    if(request.intent==BS_SUPPLICANT_RADIO_INTENT_OFF)
        return radioPower.off() && !radioPower.failure()?Error::None:stopRadio();
    if(!radioPower.off() && !radioPower.failure())return Error::None;
    const bool wasOff=radioPower.off();radioPower.request(false);
    const auto result=activateRuntime();
    if(supplicantChannel.generation()!=previous) {
        // A CHUB during startup is refreshed in place by the watchdog and no
        // longer changes the epoch here. A typed regulatory epoch is still
        // adopted if one is published; anything else is a fault teardown
        // whose fatal ERROR (or quarantine) is already queued.
        const auto *event=supplicantChannel.front();
        if(result==Error::None && !lossPending && !transport->dmaQuarantined() && supplicantChannel.queued()==1 &&
           event && event->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS){radioPower.succeeded();return Error::None;}
        const auto error=result==Error::None?Error::Firmware:result;radioPower.failed(error);return error;
    }
    if(result==Error::None){radioPower.succeeded();return Error::None;}
    // Otherwise nothing was torn down. Never leave firmware running under a
    // refused ON: confirm the stop again (OFF) if firmware was touched, else
    // restore the prior intent, e.g. ON refused during thermal holdoff.
    if(enabled || transport->isRunning()){const auto stopped=stopRadio();return stopped==Error::None?result:stopped;}
    radioPower.request(wasOff);return result;
}
void ItlMld::radioStatus(BSSupplicantRadioStatus &status) const {
    status=radioPower.status(supplicantChannel.generation(),supplicantChannel.bound(),
        transport && transport->dmaQuarantined(),lossPending,enabled);
}
// Host state of one supplicant association: scan, authentication,
// association, EAPOL, security, block ack and negotiation.
void ItlMld::clearSupplicantState() {
    scanning=scanQueued=false;externalScan={};externalProbe={};sessionRequested=authenticationPending=false;externalAuth.reset();externalAssociation.reset();externalEapol.reset();externalAuthTicks=0;
    externalSecurity.reset();externalData.reset();externalDisconnect.reset();externalManagement.reset();keyFence.reset();
    resources.release(partner);partner.groupKeys.reset();partner.integrityKeys.reset();esr={};btLeave=false;
    supplicantChannel.associationLink(0);mlKeys.reset();ml.reset();resources.clearAssociation();legacyLink.negotiation.reset();blockAck.reset();legacyLink.signal.reset();
}
bool ItlMld::disable(bool notify) {
    // TOP reset and standby stop quietly. Retire queued MLD notifications
    // and their KDEs before the old association loses its firmware.
    if(ml.selected)while(supplicantChannel.front())supplicantChannel.pop();
    if(notify && supplicantChannel.bound()) {
        supplicantChannel.advance();
        supplicantChannel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0);
    }
    mccWork.reset();mccRestart.reset();controller->setProperty("MccPolicyValid",false);
    enabled=false;lossPending=false;faultTransition=false;faultRecoverable=false;restartAfterFault=false;
    // The firmware stops below and reports no completion for a running scan;
    // its statistics clock restarts with the next start.
    if(scanning)scanStopped();
    legacyLink.load.reset();
    // Firmware stops below, which ends every BAID; Linux sends no DELBA when
    // a station is destroyed (AGG_STOP_DESTROY_STA). Buffered MPDUs belong
    // to the ended association and are dropped.
    clearSupplicantState();
    // Only a roam teardown (deauthenticateSupplicant) keeps the link and the
    // left BSS; every other stop ends both.
    const bool roamed=roamTeardown,hold=roamed && roamHold;roamTeardown=false;roamHold=hold;
    if(!roamed)roamPreviousValid=false;
    if(hold){if(roamTimer)roamTimer->setTimeoutMS(BS_SUPPLICANT_ROAM_HOLD_MS);}
    else {if(roamTimer)roamTimer->cancelTimeout();controller->setLinkStatus(kIONetworkLinkValid);}
    sessionTicks=scanTicks=0;watchdogIdleCadence=false;if(watchdogTimer)watchdogTimer->cancelTimeout();if(stateTimer)stateTimer->cancelTimeout();if(txTimer)txTimer->cancelTimeout();
    radio.ic_if.if_flags&=~(IFF_RUNNING|IFF_UP);
    if(attached && supplicantChannel.bound()) {
        // External ownership never entered the legacy RUN/RSN state machine.
        // Preserve scanned BSS nodes across a local disconnect so upstream SME
        // can authenticate a cached candidate without a competing forced scan.
        radio.ic_state=IEEE80211_S_INIT;radio.ic_mgt_timer=0;
        if(radio.ic_bss){radio.ic_bss->ni_port_valid=0;radio.ic_bss->ni_associd=0;}
        mq_purge(&radio.ic_mgtq);mq_purge(&radio.ic_pwrsaveq);
        mbuf_t packet;while((packet=ifq_dequeue(&radio.ic_if.if_snd)))mbuf_freem(packet);
    } else if(attached && stackNewState)stackNewState(&radio,IEEE80211_S_INIT,-1);
    const bool stopped=!transport || transport->stopAndQuiesce();
    if(transport){management.releaseAfterStop(stopped);data.releaseAfterStop(stopped);if(stopped){keys.reset();legacyLink.integrityKeys.reset();}}
    btActive=false;powerConfigured=false;publishPowerSave();
    resources.firmwareStopped();
    if(legacyLink.fwId!=MldLink::Invalid && (legacyLink.fwId || legacyLink.stationId || legacyLink.phyId)) {
        resources.release(legacyLink);
        const auto limits=transport->resourceLimits();
        resources.reserveLink(legacyLink,0,0,limits);resources.reserveStation(legacyLink,limits);
        memcpy(legacyLink.local,resources.local,6);
    }
    legacyLink.specId=0;
    if(stopped)publishOwnership(false);
    else controller->setProperty("StationResourceMap","DMA stop unconfirmed");
    return stopped;
}
// mac80211 __ieee80211_suspend: quiescing, timers deleted, drv_stop. The
// sleep stop pushes no event: STATE ends the supplicant's lease, and its
// replacement would bind while sleeping refuses every firmware start.
bool ItlMld::powerDown() {
    sleeping=true;resumeEnable=enabled && !supplicantChannel.bound();
    return disable(false);
}
// The restore or wake: the device lost its firmware (Linux _iwl_pci_resume
// marks IWL_TRANS_NO_FW). As after a firmware fault, one recovery epoch
// tells the bound supplicant to restart; its recovery scan starts the
// firmware through activateRuntime. Without a supplicant, a legacy
// interface that was up is enabled again.
void ItlMld::powerUp() {
    if(!sleeping)return;
    sleeping=false;
    publishPowerSave();
    if(supplicantChannel.bound()) {
        const BSSupplicantRecovery event={supplicantChannel.generation(),BS_SUPPLICANT_RECOVERY_FIRMWARE,1};
        restartAfterFault=true;controller->setProperty("RecoveryState","resumed-awaiting-service");
        if(!supplicantChannel.advance() ||
           !supplicantChannel.push(BS_SUPPLICANT_EVENT_RECOVERY,reinterpret_cast<const uint8_t *>(&event),sizeof(event)))fail(Error::NoMemory);
        return;
    }
    if(resumeEnable){resumeEnable=false;enable();}
}
void ItlMld::connectionLost(BSSupplicantDisconnected loss,uint32_t frequency) {
    if(lossPending || !supplicantChannel.bound() ||
       (!externalAuth.selected() && loss.source!=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY &&
        loss.source!=BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF))return;
    loss.previousGeneration=supplicantChannel.generation();pendingLoss=loss;lossFrequency=frequency;lossPending=true;
    externalSecurity.port(0,keys);
    if(radio.ic_bss)radio.ic_bss->ni_port_valid=0;
    roamHold=false;controller->setLinkStatus(kIONetworkLinkValid);
    mbuf_t packet;while((packet=ifq_dequeue(&radio.ic_if.if_snd)))mbuf_freem(packet);
    if(!supplicantOperations)finishConnectionLoss();else ensureFastWatchdog();
}
void ItlMld::finishSupplicantOperation() {
    if(supplicantOperations)return;
    // External methods return on the command gate. Userspace handles a failed
    // command immediately, before watchdog can run. Publish the stopped epoch
    // now, but only after every key/EAPOL/transport helper has unwound. Never
    // issue an MCC query here or from notification/helper callback frames.
    // An invalid CHUB is a fault. A valid one leaves the applied map in force
    // and the operation's result intact; the watchdog refreshes in place.
    if(enabled && !lossPending && mccWork.invalid)fail(Error::Unsupported);
    else if(enabled && !lossPending && mccWork.pending && watchdogTimer){watchdogIdleCadence=false;watchdogTimer->setTimeoutMS(0);}
    finishConnectionLoss();
}
void ItlMld::finishConnectionLoss() {
    if(!lossPending || supplicantOperations)return;
    const auto loss=pendingLoss;const auto frequency=lossFrequency;
    const bool fault=faultTransition,recover=faultRecoverable;
    const auto recovery=pendingRecovery;const auto error=pendingFault;
    const auto previous=fault?faultGeneration:loss.previousGeneration;
    const bool regulatory=!fault && loss.source==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;
    const bool radioOff=!fault && loss.source==BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF;
    // As Linux mld/mcc.c (iwl_mld_init_mcc / iwl_mld_apply_last_mcc) replays the
    // last MCC on every firmware start, confirmed regulatory, radio-off, and
    // recoverable fault teardowns keep only MCC/source intent for the next start.
    const bool retain=(regulatory || radioOff || (fault && recover)) && mccWork.accepting && !mccWork.invalid &&
        mccWork.epoch==transport->generation() && (mccWork.pending || mccWork.valid);
    const auto target=mccWork.pending?mccWork.latest:mccWork.applied;
    const bool stopped=disable();
    if(!stopped) {
        controller->setProperty("RecoveryState","failed-dma-quarantined");
        controller->setProperty("RuntimeFailure",static_cast<unsigned>(Error::Timeout),32);
        supplicantChannel.push(BS_SUPPLICANT_EVENT_ERROR,nullptr,0,0,static_cast<unsigned>(Error::Timeout));return;
    }
    if(fault && !recover) {
        if(transport)transport->abandonTopResetAttempt();
        controller->setProperty("RecoveryState","failed");
        controller->setProperty("RuntimeFailure",static_cast<unsigned>(error),32);
        if(supplicantChannel.bound())supplicantChannel.push(BS_SUPPLICANT_EVENT_ERROR,nullptr,0,0,static_cast<unsigned>(error));
        return;
    }
    if(fault && !supplicantChannel.bound()) {
        if(retain)mccRestart={target,0,true};
        if(error==Error::Thermal) {
            controller->setProperty("RecoveryState","stopped-awaiting-service");
            return;
        }
        const auto restarted=enable();
        if(restarted==Error::None) {
            controller->setProperty("RecoveryState","runtime-restarted-legacy");
            return;
        }
        disable(false);
        if(transport)transport->abandonTopResetAttempt();
        controller->setProperty("RecoveryState",transport && transport->dmaQuarantined()?"failed-dma-quarantined":"failed");
        controller->setProperty("RuntimeFailure",static_cast<unsigned>(restarted),32);
        return;
    }
    // Replace the generic reset event with an explicit transition only after
    // confirmed DMA shutdown and key erasure. No command is replayed here.
    if(previous==UINT64_MAX || supplicantChannel.generation()!=previous+1)return;
    if(retain)mccRestart={target,supplicantChannel.generation(),true};
    if(fault) {
        if(!publishRecoveryEpoch(supplicantChannel,recovery,stopped)){fail(Error::NoMemory);return;}
        restartAfterFault=true;
        controller->setProperty("RecoveryState","stopped-awaiting-service");
        return;
    }
    supplicantChannel.pop();
    const auto kind=radioOff?BS_SUPPLICANT_EVENT_RADIO_OFF:loss.source==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY?
        BS_SUPPLICANT_EVENT_REGULATORY_LOSS:BS_SUPPLICANT_EVENT_DISCONNECTED;
    if(!supplicantChannel.push(kind,reinterpret_cast<const uint8_t *>(&loss),sizeof(loss),frequency))
        fail(Error::NoMemory);
}
// Snapshot the command-gate state at association, port changes and teardown.
// An ID appears only after the corresponding firmware command succeeds.
void ItlMld::publishOwnership(bool portOpen) {
    char snapshot[320];
    const unsigned absent=MldLink::Invalid;
    const auto &local=legacyLink.local;
    const uint8_t empty[6]={};
    const auto *peer=legacyLink.stationAdded?legacyLink.peer:empty;
    snprintf(snapshot,sizeof(snapshot),
        "mlo=%u mac=%u phy=%u link=%u station=%u assocLink=%u primary=%u aid=%u "
        "requested=%x accepted=%x usable=%x dormant=%x fwActive=%x stationMask=%x port=%u "
        "generation=%llu local=%02x:%02x:%02x:%02x:%02x:%02x bssid=%02x:%02x:%02x:%02x:%02x:%02x",
        unsigned(ml.selected),resources.macAdded?resources.macId:absent,legacyLink.phyBound?legacyLink.phyId:absent,
        legacyLink.added?legacyLink.fwId:absent,legacyLink.stationAdded?legacyLink.stationId:absent,
        resources.associationLink,resources.primaryLink,resources.aid,resources.requested,resources.accepted,
        resources.accepted & ~(ml.info.disabled|ml.regulatory|ml.awaitingKeys),resources.accepted & ml.info.disabled,resources.active,
        legacyLink.stationAdded?resources.pairwise.stationMask:0,portOpen,
        static_cast<unsigned long long>(supplicantChannel.generation()),
        local[0],local[1],local[2],local[3],local[4],local[5],peer[0],peer[1],peer[2],peer[3],peer[4],peer[5]);
    controller->setProperty("StationResourceMap",snapshot);
    if(ml.selected && ml.info.accepted) {
        controller->setProperty("MlBluetoothActive",btActive);
        controller->setProperty("MlActivePhys",(legacyLink.phyBound?1U<<legacyLink.phyId:0U)|
            (partner.phyBound?1U<<partner.phyId:0U),32);
        controller->setProperty("MlMacPowerFlags",activeMacPower.flags,16);
        controller->setProperty("MlAwaitingGroupKeys",ml.awaitingKeys,16);
        controller->setProperty("MlRegulatoryBlocked",ml.regulatory,16);
        char detail[360];
        snprintf(detail,sizeof(detail),"partner=%u fwLink=%u phy=%u station=%u mgmtQueue=%x dataQueue=%x ptkMask=%x baTids=%x blocks=%x lastExit=%u error=%u fwFailures=%u load=%u scanMs=%llu enteredMs=%llu",
            partner.specId,partner.fwId,partner.phyId,partner.stationId,management.stations(),data.stations(),
            mlKeys.owners.ptkStationMask,blockAck.reorder.tids(),
            esr.reasons,esr.lastExit,esr.lastError,esr.fwFailures,esr.externalLoad,static_cast<unsigned long long>(esr.scanStart),
            static_cast<unsigned long long>(esr.entered));
        controller->setProperty("MlBaidStationMasks",esr.baStations,sizeof(esr.baStations));
        controller->setProperty("EmlsrState",detail);
        controller->setProperty("MlDeliveredUnicast",esr.delivered,sizeof(esr.delivered));
        controller->setProperty("MlAssociationInfo",&ml.info,sizeof(ml.info));
        controller->setProperty("MlKeyOwners",&mlKeys.owners,sizeof(mlKeys.owners));
        if(ml.emlsr) {
            const auto &loss=esr.beaconExit;
            snprintf(detail,sizeof(detail),"dropped=%u kept=%u lastBeaconMs=%llu lastPayloadMs=%llu indicationMs=%llu removedMs=%llu survivorPayloadMs=%llu",
                loss.dropped,loss.kept,loss.beaconMs,loss.payloadMs,loss.indicationMs,loss.removedMs,loss.survivorPayloadMs);
            controller->setProperty("MlBeaconExit",detail);
            auto &ptk=resources.pairwise.slots[0].receive;
            controller->setProperty("MlPtkRxPn",ptk,sizeof(ptk));
            // Publish only replay counters, in key-index then TID order.
            // Key bytes live in the same banks and must never enter IORegistry.
            auto publishGroupReplay=[&](const char *name,const MldLink &link) {
                uint64_t pn[4*16+4];
                for(unsigned i=0;i<4;++i) {
                    memcpy(pn+i*16,link.groupKeys.slots[i].receive,16*sizeof(uint64_t));
                    pn[64+i]=link.integrityKeys.replay(4+i);
                }
                controller->setProperty(name,pn,sizeof(pn));
            };
            publishGroupReplay("MlPrimaryGroupRxPn",legacyLink);
            if(partner.stationAdded)publishGroupReplay("MlPartnerGroupRxPn",partner);
            else controller->removeProperty("MlPartnerGroupRxPn");
        }
    } else {
        controller->removeProperty("MlBluetoothActive");controller->removeProperty("MlActivePhys");controller->removeProperty("MlMacPowerFlags");
        controller->removeProperty("MlAwaitingGroupKeys");controller->removeProperty("MlRegulatoryBlocked");
        controller->removeProperty("MlBaidStationMasks");controller->removeProperty("EmlsrState");controller->removeProperty("MlDeliveredUnicast");
        controller->removeProperty("MlAssociationInfo");
        controller->removeProperty("MlKeyOwners");
        controller->removeProperty("MlBeaconExit");controller->removeProperty("MlPtkRxPn");
        controller->removeProperty("MlPrimaryGroupRxPn");controller->removeProperty("MlPartnerGroupRxPn");
    }
}
void ItlMld::publishLink(bool active) {
    publishOwnership(active);
    // A roam teardown keeps the link up until the next BSS authorizes the
    // port or BS_SUPPLICANT_ROAM_HOLD_MS ends (roamAction).
    if(active){roamHold=false;if(roamTimer)roamTimer->cancelTimeout();}
    else if(roamHold)return;
    controller->setLinkStatus(kIONetworkLinkValid|(active?kIONetworkLinkActive:0));
}
void ItlMld::roamAction(OSObject *owner,IOTimerEventSource *) {
    auto *self=OSDynamicCast(ItlMld,owner);if(!self || !self->roamHold)return;
    self->roamHold=false;
    if(self->authorized())return;
    self->controller->setProperty("RoamHoldExpiries",++self->roamHoldExpiries,32);
    self->controller->setLinkStatus(kIONetworkLinkValid);
}
// Authentication on the command gate consumes the node populated by this
// observation. net80211 drops unsuitable beacons via a void callback.

void ItlMld::channelStatus(BSSupplicantChannels &output) const {
    // Called under the same command gate as MCC updates and scan admission.
    // Report the applied channel table, never a new country interpretation.
    output={};output.version=BS_SUPPLICANT_ABI_VERSION;output.size=sizeof(output);
    output.sequence=mccPolicySequence;
    output.count=nvm.count<BS_SUPPLICANT_MAX_CHANNELS?nvm.count:BS_SUPPLICANT_MAX_CHANNELS;
    for(unsigned i=0;i<output.count;++i) {
        const unsigned number=channelNumbers[i];const auto &channel=radio.ic_channels[number];
        auto &out=output.channels[i];out.number=number;out.frequency=SupplicantScan::frequency(number);
        // Like Linux's registered wiphy, retain the last applied channel map
        // while firmware is stopped. Activation rebuilds it before scanning;
        // a stopped firmware gate is not a regulatory channel prohibition.
        if(!channel.ic_flags)out.flags|=BS_SUPPLICANT_CHANNEL_DISABLED;
        if(channel.ic_flags&IEEE80211_CHAN_PASSIVE)out.flags|=BS_SUPPLICANT_CHANNEL_NO_IR;
        // RADAR is folded into PASSIVE by our scan table. Retain its identity
        // from the immutable NVM and the last applied MCC map for hostap.
        if((nvm.channels[i] | (regulatoryWidths.valid?regulatoryWidths.flags[i]:0))&16)
            out.flags|=BS_SUPPLICANT_CHANNEL_RADAR;
    }
    const auto &rates2G=radio.ic_sup_rates[IEEE80211_MODE_11G];
    const auto &rates5G=radio.ic_sup_rates[IEEE80211_MODE_11A];
    output.rateCount2G=rates2G.rs_nrates<BS_SUPPLICANT_MAX_RATES?rates2G.rs_nrates:BS_SUPPLICANT_MAX_RATES;
    output.rateCount5G=rates5G.rs_nrates<BS_SUPPLICANT_MAX_RATES?rates5G.rs_nrates:BS_SUPPLICANT_MAX_RATES;
    for(unsigned i=0;i<output.rateCount2G;++i)output.rates2G[i]=(rates2G.rs_rates[i]&IEEE80211_RATE_VAL)*5;
    for(unsigned i=0;i<output.rateCount5G;++i)output.rates5G[i]=(rates5G.rs_rates[i]&IEEE80211_RATE_VAL)*5;
}
void ItlMld::linkStatus(BSSupplicantLink &link) const {
    link={};link.version=BS_SUPPLICANT_ABI_VERSION;link.size=sizeof(link);link.generation=supplicantChannel.generation();
    if(!enabled || !legacyLink.queuesReady || !externalAssociation.associated())return;
    link.associated=1;link.frequency=externalAssociation.request().frequency;
    link.beacons=legacyLink.signal.count();link.signalDbm=legacyLink.signal.average();
    memcpy(link.bssid,externalAssociation.request().bssid,6);
}
void ItlMld::detach() {
    disable();
    if(attached){ieee80211_ifdetach(&radio.ic_if);if_detach(&radio.ic_if);attached=false;}
    if(stateTimer){if(stateAdded)loop->removeEventSource(stateTimer);stateTimer->release();stateTimer=nullptr;stateAdded=false;}
    if(txTimer){if(txAdded)loop->removeEventSource(txTimer);txTimer->release();txTimer=nullptr;txAdded=false;}
    if(watchdogTimer){if(watchdogAdded)loop->removeEventSource(watchdogTimer);watchdogTimer->release();watchdogTimer=nullptr;watchdogAdded=false;}
    if(roamTimer){roamTimer->cancelTimeout();if(roamAdded)loop->removeEventSource(roamTimer);roamTimer->release();roamTimer=nullptr;roamAdded=false;}
    if(transport){transport->closeDevice();const bool releaseOk=!transport->dmaQuarantined();management.releaseMemory(releaseOk);data.releaseMemory(releaseOk);if(controller && transport->getProvider()==controller)transport->detach(controller);transport->release();transport=nullptr;}
}
Error ItlMld::mac(unsigned action,bool associated) {
    wire::MacConfiguration cmd={};cmd.id=resources.macId;cmd.action=action;cmd.type=5;memcpy(cmd.address,resources.local,6);
    cmd.filters=wire::stationMacFilters(associated);cmd.nicNotAck=1;cmd.associated=associated;
    if(associated && radio.ic_bss)cmd.associationId=resources.aid;
    if(associated && ml.selected){cmd.esrTimeout=ml.transitionTimeout;cmd.mediumSync=ml.mediumSync;}
    // iface.c iwl_mld_set_wifi_gen: he_support from the AP station's HE
    // capabilities, which mac80211 sets only from the association response.
    cmd.he=associated && legacyLink.negotiation.associated && legacyLink.negotiation.peer.he;
    // #671 eht_support likewise from the AP station's EHT capabilities.
    cmd.eht=associated && legacyLink.negotiation.associated && legacyLink.negotiation.peer.eht;
    const auto result=command(MacConfiguration,&cmd,sizeof(cmd));
    if(result==Error::None && action==1)resources.macAdded=true;
    return result;
}
// The gate holds the BSS node for this snapshot. ADD and REMOVE also run
// without a selected node, as in iwl_mld_add_link_to_fw and iwl_mld_rm_link_from_fw.
Error ItlMld::link(MldLink &owner,const ieee80211_node *node,wire::LinkPhase phase) {
    if(phase==wire::LinkPhase::Add) {
        const auto cmd=wire::addLink(owner.local,owner.fwId,resources.macId,owner.specId);
        const auto result=command(LinkConfiguration,&cmd,sizeof(cmd));
        if(result==Error::None)owner.added=true;
        return result;
    }
    if(phase==wire::LinkPhase::Remove) {
        const auto cmd=wire::removeLink(owner.fwId,owner.specId);
        const auto result=command(LinkConfiguration,&cmd,sizeof(cmd));
        if(result==Error::None)owner.added=false;
        return result;
    }
    // Every MODIFY carries Linux's complete snapshot (Wire.hpp:modifyLink).
    wire::LinkSnapshot state={};state.phy=0xff;
    unsigned control=0;ht::Band band=ht::Band::Ghz24;nodeChannel(node,control,band);
    const auto chandef=owner.negotiation.phy(control,band);
    switch(phase) {
    case wire::LinkPhase::Open:
        // mac80211 do_open: ERP reset notify on the unbound link, before any
        // channel context (no rates, no beacon interval yet).
        state.mask=wire::LinkMaskOpen;break;
    case wire::LinkPhase::Bind:
    case wire::LinkPhase::Activate:
    case wire::LinkPhase::Deactivate:
        // mac80211.c:iwl_mld_assign_vif_chanctx: RATES_INFO with the PHY while
        // inactive, then link.c:iwl_mld_activate_link ACTIVE. At that point
        // mac80211 has set basic rates and beacon_int from the BSS
        // (ieee80211_mgd_setup_link_sta) but ERP/DTIM only on association.
        if(!owner.phyBound)return Error::NotReady;
        // link.c:444-476 iwl_mld_deactivate_link: MODIFY ACTIVE with
        // active 0 while the channel context is still assigned.
        state.phy=owner.phyId;state.active=phase==wire::LinkPhase::Activate;
        state.mask=phase==wire::LinkPhase::Bind?wire::LinkModifyRates:wire::LinkModifyActive;
        state.cck=0xf;state.ofdm=0x15;
        if(node && radio.ic_state>=IEEE80211_S_AUTH) {
            SupplicantAssociation::basicRates({node->ni_rates.rs_rates,node->ni_rates.rs_nrates},state.cck,state.ofdm);
            state.beaconInterval=node->ni_intval;
        }
        // link.c:243-244 MAC_QOS_FLG_TGN for any chandef that is not 20_NOHT.
        if(chandef.mode!=ht::Mode::Legacy)state.qosFlags=2;
        break;
    case wire::LinkPhase::Associated:
        // link.c:iwl_mld_link_set_associated; the PHY field is ignored on an
        // active link but Linux still sends it.
        if(!owner.phyBound)return Error::NotReady;
        state.phy=owner.phyId;state.active=true;state.mask=wire::LinkMaskAssociated;
        state.cck=0xf;state.ofdm=0x15;
        if(node) {
            SupplicantAssociation::basicRates({node->ni_rates.rs_rates,node->ni_rates.rs_nrates},state.cck,state.ofdm);
            state.shortPreamble=(node->ni_capinfo&0x20)!=0;state.shortSlot=(node->ni_capinfo&0x400)!=0;
            state.beaconInterval=node->ni_intval;
            state.dtimInterval=state.beaconInterval*(node->ni_dtimperiod?node->ni_dtimperiod:1);
        }
        if(chandef.mode!=ht::Mode::Legacy)state.qosFlags=2;
        if(owner.negotiation.associated) {
            // mac80211 ieee80211_handle_bss_capability (ERP preamble and CTS
            // protection, short slot on 5 GHz) and the negotiated EDCA, QoS
            // flags and HT protection (link.c:172-246).
            const auto &q=owner.negotiation.qos;
            for(unsigned ac=0;ac<4;++ac)state.qos[ac]=q.ac[ac];
            state.qosFlags=q.flags;state.protection=q.protection;
            if(node) {
                state.shortPreamble=ht::shortPreamble(owner.negotiation.response,node->ni_capinfo);
                state.shortSlot=ht::shortSlot(node->ni_capinfo,control);
            }
            // link.c:325-388: HE parameters once associated with HE support.
            const auto &he=owner.negotiation.he;
            if(he.enabled) {
                state.mask=wire::LinkMaskAssociatedHe;
                state.packetExtension=he.peDuration;state.ecwMin=he.ecwMin;state.ecwMax=he.ecwMax;
                for(unsigned ac=0;ac<4;++ac)for(unsigned i=0;i<4;++i)state.heBackoff[ac][i]=he.backoff[ac][i];
                state.bssColor=he.color;state.rtsThreshold=he.rtsThreshold;state.ulMuDisable=he.ulMuDisable;state.flags=he.flags;
            }
        }
        break;
    default:return Error::Invalid;
    }
    auto cmd=wire::modifyLink(owner.local,state,owner.fwId,resources.macId,owner.specId);
    if(phase==wire::LinkPhase::Deactivate && esr.quiet==owner.specId)cmd.blockTx=1;
    // iwl_mld_change_link_in_fw supplies the transmitting BSSID for beacon tracking.
    if(owner.profileIndex && externalAuth.selected()) {
        memcpy(cmd.referenceBssid,owner.profileTransmitter,6);cmd.bssidIndex=owner.profileIndex;
    }
    const auto result=command(LinkConfiguration,&cmd,sizeof(cmd));
    if(result==Error::None) {
        if(phase==wire::LinkPhase::Activate)resources.active|=owner.specBit();
        if(phase==wire::LinkPhase::Deactivate)resources.active&=~owner.specBit();
    }
    return result;
}
Error ItlMld::authenticate() {
    if(policyBlocked())return Error::Busy;
    auto *node=radio.ic_bss;if(!node || !node->ni_chan || !node->ni_chan->ic_flags)return Error::Invalid;
    if(legacyLink.queuesReady) {const auto result=restartRuntime();if(result!=Error::None)return result;}
    if(policyBlocked())return Error::Busy;
    if(!node->ni_chan->ic_flags)return Error::Invalid;
    unsigned number=0;ht::Band band=ht::Band::Ghz24;nodeChannel(node,number,band);
    // mac80211 assigns the channel context with the AP's chandef before
    // authentication; mld/phy.c programs the control channel, width and
    // control position (legacy 20 MHz unless a BSS was negotiated here) on
    // the channel's band (#673: PHY_BAND_6 for a 6 GHz node).
    const auto chandef=legacyLink.negotiation.phy(number,band);
    auto channel=wire::phyContext(legacyLink.phyBound?2:1,number,ht::phyBand(band),chandef.phyWidth(),chandef.controlPosition(),chandef.punctured);
    if(ml.selected) {
        // Replace the scan-time default link before assigning its PHY. The
        // firmware ADD owns the IEEE ID for the lifetime of that context.
        if(legacyLink.specId!=ml.info.ap.id) {
            auto result=link(legacyLink,node,wire::LinkPhase::Remove);
            if(result!=Error::None)return result;
            legacyLink.specId=ml.info.ap.id;
            result=link(legacyLink,node,wire::LinkPhase::Add);
            if(result==Error::None)result=link(legacyLink,node,wire::LinkPhase::Open);
            if(result!=Error::None)return result;
        }
        resources.selectLegacy(legacyLink,node->ni_bssid);
        memcpy(resources.peer,ml.info.ap.address,6);
    } else resources.selectLegacy(legacyLink,node->ni_bssid);
    channel.id=legacyLink.phyId;
    Error result=command(PhyContext,&channel,sizeof(channel));if(result!=Error::None)return result;legacyLink.phyBound=true;
    if((result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Bind))!=Error::None)return result;
    if((result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Activate))!=Error::None)return result;
    // #673 mac80211.c:1224-1225: a station's 6 GHz link gets the AP's power
    // type and envelope after activation. power.c only logs a failure.
    if(band==ht::Band::Ghz6) {
        wire::TxPowerConstraints constraints={};
        const bool built=six::txPowerConstraints(legacyLink.negotiation,sixBand,constraints);
        controller->setProperty("ApTxPowerType",built?constraints.apType:0xffU,8);
        constraints.link=legacyLink.fwId;
        if(built)controller->setProperty("ApTxPowerResult",static_cast<unsigned>(
            command(ApTxPowerConstraints,&constraints,sizeof(constraints),1)),8);
    }
    if((result=configureStation(legacyLink,node,false))!=Error::None)return result;
    if((result=configureRates(legacyLink,radio.ic_bss))!=Error::None)return result;
    if((result=management.create(transport,resources.pairwise.stationMask,15))!=Error::None)return result;
    if((result=data.create(transport,resources.pairwise.stationMask,0))!=Error::None)return result;
    legacyLink.queuesReady=true;publishOwnership(false);return protectSession();
}
Error ItlMld::configureRates(const MldLink &owner,const ieee80211_node *node) {
    if(!node)return Error::Invalid;
    uint16_t legacyRates=0;
    const uint8_t legacy[]={2,4,11,22,12,18,24,36,48,72,96,108};
    for(unsigned r=0;r<node->ni_rates.rs_nrates;++r)for(unsigned i=0;i<12;++i)
        if((node->ni_rates.rs_rates[r]&127)==legacy[i])legacyRates|=static_cast<uint16_t>(1U<<i);
    if(!legacyRates)return Error::Unsupported;
    // mld/tlc.c: NON_HT from the BSS rates until association, then the
    // negotiated HT/VHT capabilities; 20 MHz until authorized.
    unsigned control=0;ht::Band band=ht::Band::Ghz24;nodeChannel(node,control,band);
    const auto rates=ht::rates(owner.negotiation.associated?owner.negotiation.peer:ht::Peer(),legacyRates,owner.negotiation.phy(control,band),
        owner.negotiation.authorizedRates,ownCapabilities(),3839,owner.stationBit(),owner.phyId);
    return command(RateConfiguration,&rates,sizeof(rates));
}
Error ItlMld::restartRuntime() {
    roamHold=false;controller->setLinkStatus(kIONetworkLinkValid);
    mccWork.reset();
    const bool stopped=transport->stopAndQuiesce();management.releaseAfterStop(stopped);data.releaseAfterStop(stopped);
    btActive=false;powerConfigured=false;publishPowerSave();
    if(stopped){keys.reset();legacyLink.integrityKeys.reset();mlKeys.reset();}
    // Like Linux during a firmware restart (agg.c:622-630), only host BA
    // state is cleared: the restarted firmware has no BAID.
    blockAck.reset();
    resources.release(partner);partner.groupKeys.reset();partner.integrityKeys.reset();esr={};btLeave=false;
    resources.firmwareStopped();
    if(legacyLink.fwId!=MldLink::Invalid && (legacyLink.fwId || legacyLink.stationId || legacyLink.phyId)) {
        resources.release(legacyLink);
        const auto limits=transport->resourceLimits();
        resources.reserveLink(legacyLink,0,0,limits);resources.reserveStation(legacyLink,limits);
        memcpy(legacyLink.local,resources.local,6);
    }
    legacyLink.specId=0;
    if(stopped)publishOwnership(false);
    else controller->setProperty("StationResourceMap","DMA stop unconfirmed");
    scanning=false;sessionRequested=authenticationPending=false;sessionTicks=scanTicks=0;
    // stopAndQuiesce preserves a critical event observed before/during stop.
    // Consume it only after RX is stopped, before any firmware reload.
    if(transport->consumeThermalFault()){fail(Error::Thermal);return Error::Thermal;}
    if(thermalHoldoff.blocked(monotonicMilliseconds()))return Error::Busy;
    if(!stopped)return Error::NotReady;
    mccWork.reset(true);
    if(!startRuntimeFirmware(*transport, *controller)){transport->finishTopReset(false);return Error::NotReady;}
    auto result=initializePhy();if(result==Error::None)result=configureRuntime();
    if(!transport->finishTopReset(result==Error::None) && result==Error::None)
        result=transport->topResetFailed()?Error::NotReady:Error::Firmware;
    return result;
}
// #92: a roam inside the ESS keeps the firmware running. mac80211
// ieee80211_set_disassoc(tx=false) for the next authentication, with iwlmld's
// IEEE80211_VIF_REMOVE_AP_AFTER_DISASSOC (mld/mac80211.c:705), in order:
// the queues are flushed; BSS_CHANGED_ASSOC sends MAC MODIFY not associated
// (mac80211.c:1434-1470); sta_info_flush stops the RX BA sessions
// (sta_info.c:1348 AGG_STOP_DESTROY_STA, BAID REMOVE, no DELBA), removes the
// keys (sta_info.c:1578), then iwl_mld_remove_sta removes the TX queues and
// the station (sta.c:898-930); ieee80211_link_release_channel runs
// iwl_mld_unassign_vif_chanctx: session protection cancelled, LINK MODIFY
// inactive, LINK REMOVE and ADD (mac80211.c:1247-1292), then
// iwl_mld_remove_chanctx sends PHY REMOVE (mac80211.c:1006-1014).
// Not sent: the AUTHORIZED->ASSOC TLC update and the BSS_CHANGED_QOS/HT
// LINK MODIFY; their station and link are removed a few commands later.
// The port has no TXPATH_FLUSH; with the port closed nothing new is queued
// and the bounded drain waits out what is in flight. On success the state
// is that of a freshly started runtime (MAC added, link added and inactive,
// no PHY, station or key), and authenticate() adds the next BSS.
Error ItlMld::roamInPlace() {
    if(!enabled || !legacyLink.queuesReady || !legacyLink.phyBound || policyBlocked())return Error::NotReady;
    // A promoted affiliate uses a different default FW context. The
    // normal restart path reinstates link/PHY/station zero for the next BSS.
    if(legacyLink.fwId)return Error::Unsupported;
    const auto *node=radio.ic_bss;if(!node || !node->ni_chan)return Error::NotReady;
    unsigned control=0;ht::Band band=ht::Band::Ghz24;nodeChannel(node,control,band);
    const auto chandef=legacyLink.negotiation.phy(control,band);
    const auto generation=supplicantChannel.generation();
    Error result=drainBoundary([&](){return management.pending()!=0 || data.pending()!=0;},[&](){return transport->dispatchPending();},
        [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
    if(result==Error::None && partner.added)result=changeEmlsr(false);
    if(result==Error::None)result=mac(2,false);
    // iwl_mld_vif_cfg_changed: leaving the BSS turns the periodic statistics off.
    if(result==Error::None)requestStatistics(false);
    auto remove=[this](uint8_t tid){return removeBaid(tid);};
    auto drop=[](Bytes,uint32_t,bool){};
    for(uint8_t tid=0;tid<8 && result==Error::None;++tid)result=blockAck.stop(tid,remove,drop);
    for(unsigned id=0;id<4 && result==Error::None;++id)result=keys.remove(id,false,this,sendKey);
    for(unsigned id=0;id<4 && result==Error::None;++id)result=keys.remove(id,true,this,sendKey);
    for(unsigned id=4;id<8 && result==Error::None;++id)result=legacyLink.integrityKeys.remove(id,this,sendKey);
    if(result==Error::None)result=data.remove();
    if(result==Error::None)result=management.remove();
    if(result==Error::None) {
        const wire::StationRemove cmd={legacyLink.stationId};result=command(StationRemove,&cmd,sizeof(cmd));
        if(result==Error::None)resources.stationRemoved(legacyLink);
    }
    if(result==Error::None)result=cancelSession();
    if(result==Error::None)result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Deactivate);
    if(result==Error::None)result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Remove);
    if(result==Error::None){legacyLink.specId=0;result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Add);}
    if(result==Error::None) {
        auto channel=wire::phyContext(3,control,ht::phyBand(band),chandef.phyWidth(),chandef.controlPosition(),chandef.punctured);
        channel.id=legacyLink.phyId;
        result=command(PhyContext,&channel,sizeof(channel));
    }
    if(result!=Error::None)return result;
    // The firmware holds no station, key, queue or BAID of the left BSS.
    legacyLink.queuesReady=legacyLink.phyBound=false;keys.reset();legacyLink.integrityKeys.reset();
    // The acknowledgement the owner reads, as disable() publishes it.
    if(supplicantChannel.bound()){supplicantChannel.advance();supplicantChannel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0);}
    clearSupplicantState();
    publishOwnership(false);roamTeardown=false;
    if(roamHold){if(roamTimer)roamTimer->setTimeoutMS(BS_SUPPLICANT_ROAM_HOLD_MS);}
    else {if(roamTimer)roamTimer->cancelTimeout();controller->setLinkStatus(kIONetworkLinkValid);}
    sessionTicks=scanTicks=0;if(stateTimer)stateTimer->cancelTimeout();if(txTimer)txTimer->cancelTimeout();
    radio.ic_state=IEEE80211_S_INIT;radio.ic_mgt_timer=0;
    if(radio.ic_bss){radio.ic_bss->ni_port_valid=0;radio.ic_bss->ni_associd=0;}
    mq_purge(&radio.ic_mgtq);mq_purge(&radio.ic_pwrsaveq);
    mbuf_t packet;while((packet=ifq_dequeue(&radio.ic_if.if_snd)))mbuf_freem(packet);
    return Error::None;
}
Error ItlMld::associate() {
    // mac80211.c:1830-1842 AUTH -> ASSOC updates the station and TLC with the
    // negotiated capabilities before the vif association (MAC, LINK) change.
    if(auto *node=radio.ic_bss) {
        if(ml.selected){resources.requested=ml.info.requested;resources.accepted=ml.info.accepted;}
        else resources.selectLegacy(legacyLink,node->ni_bssid);
        resources.aid=node->ni_associd&0x3fff;
    }
    Error result=configureStation(legacyLink,radio.ic_bss,true);
    if(result==Error::None)result=configureRates(legacyLink,radio.ic_bss);
    if(result==Error::None)result=mac(2,true);
    // iwl_mld_vif_cfg_changed requests the statistics with the MAC's
    // association (BSS_CHANGED_ASSOC), before the link change.
    if(result==Error::None)requestStatistics(true);
    if(result==Error::None)result=link(legacyLink,radio.ic_bss,wire::LinkPhase::Associated);
    // Associated MAC must own the medium before releasing protection.
    if(result==Error::None)result=cancelSession();
    if(result==Error::None){resources.accepted|=legacyLink.specBit();publishOwnership(false);}
    return result;
}
// Linux iwl_mld_vif_cfg_changed (mld/mac80211.c), BSS_CHANGED_ASSOC: when the
// station associates, the firmware's statistics are cleared and requested
// every 5 s (iwl_mld_clear_stats_in_fw, iwl_mld_request_periodic_fw_stats);
// when it leaves the BSS the notifications are turned off. Called on the
// command gate from associate() and roamInPlace(). As in Linux the result is
// not checked by the caller: without statistics the load reads low and
// connected scans keep WILD timing. A firmware that does not advertise
// version 1 of the command is sent nothing.
void ItlMld::requestStatistics(bool enable) {
    legacyLink.load.reset();
    if(transport->commandVersions().command(TrafficLoad::Command)!=1)return;
    Error result=Error::None;
    if(enable){const auto clear=TrafficLoad::clear();result=command(TrafficLoad::Command,clear.bytes,sizeof(clear.bytes));}
    if(result==Error::None){const auto periodic=TrafficLoad::periodic(enable);result=command(TrafficLoad::Command,periodic.bytes,sizeof(periodic.bytes));}
    if(result!=Error::None)controller->setProperty("TrafficLoadRequestError",static_cast<unsigned>(result),32);
}
// Registry readout of ScanCadence (milliseconds), written when a connected
// scan starts or ends.
void ItlMld::publishConnectedScans() {
    const auto &c=connectedScans;
    controller->setProperty("ScanConnectedCount",c.count,32);
    controller->setProperty("ScanConnectedGapMs",c.gap,32);
    controller->setProperty("ScanConnectedGapMinMs",c.gapMin,32);
    controller->setProperty("ScanConnectedGapMaxMs",c.gapMax,32);
    controller->setProperty("ScanConnectedDurationMs",c.duration,32);
    controller->setProperty("ScanConnectedDurationMaxMs",c.durationMax,32);
}
// A scan ended without the firmware's completion being processed: the abort
// wait expired, or the firmware is being stopped under the scan (connection
// loss, fault, radio off). The caller clears scanning.
void ItlMld::scanStopped() {
    controller->setProperty("ScanEndedUnreportedCount",++scanUnreported,32);
    if(connectedScans.finish(monotonicMilliseconds()))publishConnectedScans();
}
Error ItlMld::scan(bool sixGhzPart) {
    if(policyBlocked() || scanning)return Error::Busy;
    const auto cancelled=cancelSession();if(cancelled!=Error::None)return cancelled;
    BSSupplicantScan selection=externalScan;
    if(!supplicantChannel.bound()) {
        selection={};selection.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(selection.lease),1};
        if(radio.ic_des_esslen) {
            selection.ssidCount=1;selection.ssids[0].length=radio.ic_des_esslen;
            memcpy(selection.ssids[0].data,radio.ic_des_essid,radio.ic_des_esslen);
        }
    }
    SupplicantScan::Channel permitted[51];unsigned count=0;
    for(unsigned i=0;i<51 && i<nvm.count;++i) {
        const auto &channel=radio.ic_channels[channelNumbers[i]];if(!channel.ic_flags)continue;
        permitted[count++]={channelNumbers[i],(channel.ic_flags&IEEE80211_CHAN_PASSIVE)!=0};
    }
    auto &request=scanScratch;const auto uid=(scanUid+1)&3;
    // Linux iwl_mld_get_scan_type, evaluated for each part of a split scan
    // as cfg80211 starts each part as its own hardware scan: an active link
    // selects WILD, MILD or FRAGMENTED timing by the measured traffic load.
    const bool associated=externalAssociation.associated() || radio.ic_state==IEEE80211_S_RUN;
    const auto type=SupplicantScan::type(associated,legacyLink.load.level());
    const auto *target=supplicantChannel.bound() && externalProbe.length?&externalProbe:nullptr;
    if(target) {
        const unsigned freq=selection.frequencies[0];
        if(SupplicantScan::sixGhzFrequency(freq)) {
            const unsigned index=six::indexOf(six::channelOf(freq));
            if(!sixBand.usable(six::channelOf(freq)) || sixBand.channels[index].passive)return Error::Invalid;
        } else {
            bool active=false;
            for(unsigned i=0;i<count;++i)
                if(SupplicantScan::frequency(permitted[i].number)==freq)active=!permitted[i].passive;
            if(!active)return Error::Invalid;
        }
    }
    const bool firstPart=!sixGhzPart;
    // #672 cfg80211_scan with WIPHY_FLAG_SPLIT_SCAN_6GHZ: the 2.4/5 GHz
    // channels first, the 6 GHz part when that completes; a request with
    // only 6 GHz channels starts with the 6 GHz part. Only a supplicant scan
    // reaches 6 GHz (net80211 has no 6 GHz channels).
    if(!sixGhzPart) {
        sixScan.begin(supplicantChannel.bound() && six::Scan::wants(selection,sixBand));
        // A directed request names a BSS already observed on its own channel.
        // Supply it to the 6 GHz builder even on a non-PSC (no split-scan RNR).
        if(esr.survey && sixScan.pending){
            // An already-accepted non-PSC affiliate has a known channel even
            // if this passive survey hears no RNR in its first part.
            for(unsigned id=0;id<BS_ML_LINKS;++id)if((ml.info.accepted&~ml.info.disabled)&(1U<<id)){
                const auto &bss=ml.info.links[id];
                if(!SupplicantScan::sixGhzFrequency(bss.frequency))continue;
                auto &ap=sixScan.colocated.aps[sixScan.colocated.count++];
                ap.channel=static_cast<uint8_t>(six::channelOf(bss.frequency));memcpy(ap.bssid,bss.bssid,6);
            }
        }
        if(target && sixScan.pending) {
            auto &ap=sixScan.colocated.aps[sixScan.colocated.count++];
            ap.channel=static_cast<uint8_t>(six::channelOf(selection.frequencies[0]));
            memcpy(ap.bssid,target->bssid,6);
            const auto &ssid=selection.ssids[0];
            ap.ssidLength=ssid.length;memcpy(ap.ssid,ssid.data,ssid.length);
            ap.shortValid=true;ap.shortSsid=six::shortSsid(ssid.data,ssid.length);
        }
        if(!SupplicantScan::selects(selection,permitted,count) && sixScan.pending)sixGhzPart=true;
        else if(!SupplicantScan::build(selection,permitted,count,radio.ic_myaddr,uid,request,type))return Error::Invalid;
    }
    if(sixGhzPart) {
        six::Plan plan;
        const bool built=sixScan.pending && six::build(selection,sixBand,sixScan.colocated,
            ownCapabilities(),
            radio.ic_myaddr,uid,request,type,&plan,target!=nullptr);
        sixScan.pending=false;sixScan.lastChannels=plan.channels;sixScan.lastColocated=plan.colocated;
        controller->setProperty("Scan6GhzChannels",plan.channels,32);
        controller->setProperty("Scan6GhzColocated",plan.colocated,32);
        controller->setProperty("Scan6GhzPassive",plan.passive,32);
        if(!built)return Error::Invalid;
        sixScan.second=true;controller->setProperty("Scan6GhzParts",++sixScan.parts,32);
    }
    if(target && !SupplicantScan::direct(request,*target))return Error::Invalid;
    scanUid=uid;
    const auto result=command(ScanRequest,&request,sizeof(request));
    if(result==Error::None) {
        // Last successfully submitted policy, not a completion report. Publish
        // only scan parameters/channel records: no SSIDs, MAC or probe payload.
        // Wire.hpp defines the packed v18 layouts; all multi-byte fields are LE.
        controller->setProperty("ScanSubmittedVersion",transport->commandVersions().command(ScanRequest),8);
        controller->setProperty("ScanSubmittedUid",uid,32);
        if(target) {
            mlResponseSeen=false;controller->setProperty("ScanMlResponseSeen",false);
            mlResponseLinks=0;controller->setProperty("ScanMlResponseLinks",mlResponseLinks,16);
            controller->setProperty("ScanMlProbeBssid",request.probe+16,6);
            controller->setProperty("ScanMlProbeFrequency",selection.frequencies[0],32);
            controller->setProperty("ScanMlProbeIE",request.probe+request.common.offset,request.common.length);
        }
        controller->setProperty("ScanSubmittedPriority",request.priority,32);
        controller->setProperty("ScanSubmittedAssociated",associated);
        controller->setProperty("ScanSubmittedMccSequence",mccPolicySequence,32);
        if(auto *map=controller->getProperty("MccChannelFlags"))controller->setProperty("ScanSubmittedMccChannelFlags",map);
        controller->setProperty("ScanSubmittedGeneral",&request.general,sizeof(request.general));
        controller->setProperty("ScanSubmittedChannelParameters",&request.channelFlags,4);
        controller->setProperty("ScanSubmittedChannels",request.channels,
            static_cast<unsigned>(request.count*sizeof(request.channels[0])));
        controller->setProperty("ScanSubmittedSequence",++scanSubmissions,32);
        static const char *const typeNames[4]={"unassociated","wild","mild","fragmented"};
        const auto typeIndex=static_cast<unsigned>(type);
        controller->setProperty("ScanSubmittedType",typeNames[typeIndex]);
        controller->setProperty("ScanSubmittedLoadPercent",legacyLink.load.percent(),32);
        ++scanTypeCounts[typeIndex];
        controller->setProperty("ScanMildCount",scanTypeCounts[2],32);
        controller->setProperty("ScanFragmentedCount",scanTypeCounts[3],32);
        scanning=true;scanTicks=SupplicantScan::watchdogTicks(type);ensureFastWatchdog();
        // The 6 GHz part and directed profile requests extend the same survey.
        if(firstPart && !target)roamCandidates.beginScan();
        if(associated && firstPart){
            connectedScans.start(monotonicMilliseconds());publishConnectedScans();
        }
        // A connected scan keeps the link, port and data path up.
        if(!associated)controller->setLinkStatus(kIONetworkLinkValid);
    }
    return result;
}
// Linux mld/scan.c:iwl_mld_scan_stop: SCAN_ABORT_UMAC for the running UID,
// then wait (1 s) for SCAN_COMPLETE unless the command failed or firmware
// reports NOT_FOUND (2, completion already queued). The scan is over either way.
void ItlMld::abortScan() {
    if(!enabled || !scanning)return;
    uint8_t request[8]={};put32(request,scanUid);
    uint8_t reply[4]={};size_t size=sizeof(reply);
    const auto result=transport->send(ScanAbort,{request,sizeof(request)},reply,size);
    if(result==Error::None && size==sizeof(reply) && bigsurf::u32(reply)!=2) {
        const auto generation=supplicantChannel.generation();
        drainBoundary([&](){return scanning;},[&](){return transport->dispatchPending();},
            [&](){return enabled && !policyBlocked() && generation==supplicantChannel.generation();},[](){IOSleep(1);});
    }
    // The completion handler ran inside the wait and cleared scanning: the
    // firmware's completion arrived within the wait. Its SCAN_DONE does not
    // reach the owner: the teardown that follows (disable() or roamInPlace())
    // advances the channel generation, which empties the event ring. The
    // owner reports the aborted scan itself, before its disconnect event
    // (driver_bigsurf.c, disconnectScan). Otherwise no completion was seen.
    if(!scanning)controller->setProperty("ScanAbortDisconnectCount",++scanDisconnectAborts,32);
    else scanStopped();
    scanning=false;scanTicks=0;
}
int ItlMld::newState(ieee80211com *ic,ieee80211_state next,int argument) {
    auto *self=backend(ic);if(!self || !self->stateTimer)return ENXIO;
    if(self->policyBlocked())return EBUSY;
    if(self->supplicantChannel.bound() && self->externalAuth.selected())return EBUSY;
    if(self->supplicantChannel.bound() && next==IEEE80211_S_SCAN) {
        if(self->scanning || self->scanQueued)return EBUSY;
        self->scanQueued=true;
    }
    self->requested=next;self->requestedArgument=argument;self->stateTimer->setTimeoutMS(0);return 0;
}
void ItlMld::stateAction(OSObject *owner,IOTimerEventSource *) {
    auto *self=OSDynamicCast(ItlMld,owner);
    if(!self || !self->enabled)return;
    if(self->policyBlocked()){self->mccWork.stateDeferred=true;return;}
    Error result=Error::None;const auto state=self->requested;
    if(state==IEEE80211_S_SCAN){
        self->scanQueued=false;
        if(self->scanning)return;
        // SCAN->SCAN in net80211 means a host-channel probe, not a new
        // firmware scan. Cleanup is required when entering from another state.
        if(self->radio.ic_state!=IEEE80211_S_SCAN) {
            self->stackScanTransition=true;
            const int transition=self->stackNewState(&self->radio,state,self->requestedArgument);
            self->stackScanTransition=false;
            if(transition){self->fail(Error::Firmware);return;}
        }
        result=self->scan();if(result==Error::Busy)return;
    }
    else if(state==IEEE80211_S_AUTH)result=self->authenticate();
    else if(state==IEEE80211_S_RUN)result=self->associate();
    if(result!=Error::None){self->fail(result);return;}
    if(self->policyBlocked()){self->mccWork.interrupted=true;return;}
    if(state==IEEE80211_S_AUTH && self->authenticationPending)return;
    if(state!=IEEE80211_S_SCAN){
        self->stackNewState(&self->radio,state,self->requestedArgument);
        if(self->radio.ic_mgt_timer)self->ensureFastWatchdog();
    }

}
void ItlMld::startOutput(_ifnet *ifp) {auto *self=static_cast<ItlMld *>(ifp->if_softc);if(self && self->enabled)self->txTimer->setTimeoutMS(0);}
void ItlMld::txAction(OSObject *owner,IOTimerEventSource *) {
    if(auto *self=OSDynamicCast(ItlMld,owner))self->drainTx();
}
void ItlMld::drainTx() {
    if(policyBlocked() || !enabled || !legacyLink.queuesReady || keys.faulted())return;
    if(supplicantChannel.bound()){drainSupplicantOutput();return;}
    for(unsigned budget=0;budget<128;++budget) {
        if(management.pending()>=254 || data.pending()>=254)break;
        ieee80211_node *node=nullptr;mbuf_t packet=mq_dequeue(&radio.ic_mgtq);bool mgmt=packet!=nullptr;
        if(packet)node=reinterpret_cast<ieee80211_node *>(mbuf_pkthdr_rcvif(packet));
        else {
            if(radio.ic_state!=IEEE80211_S_RUN)break;
            packet=ifq_dequeue(&radio.ic_if.if_snd);if(!packet)break;
            packet=ieee80211_encap(&radio.ic_if,packet,&node);if(!packet)continue;
        }
        if(mbuf_pullup(&packet,24)!=0){if(node)ieee80211_release_node(&radio,node);continue;}
        auto *header=static_cast<ieee80211_frame *>(mbuf_data(packet));bool firmwareEncryption=false;
        if(header->i_fc[1]&IEEE80211_FC1_PROTECTED) {
            auto *key=ieee80211_get_txkey(&radio,header,node);
            if(mgmt || !key || key->k_cipher!=IEEE80211_CIPHER_CCMP ||
               (key->k_flags&IEEE80211_KEY_GROUP) || !keys.matches(key->k_id,false,key->k_key,key->k_len)) {
                mbuf_freem(packet);if(node)ieee80211_release_node(&radio,node);continue;
            }
            // MLD inserts IV/MIC and advances TX PN itself; no host IV or
            // software ciphertext is supplied (Linux mld/tx.c).
            firmwareEncryption=true;
        }
        const unsigned headerLength=ieee80211_get_hdrlen(header);auto &bytes=txScratch;
        const size_t length=mbuf_pkthdr_len(packet);
        Error result=length<=sizeof(bytes) && mbuf_copydata(packet,0,length,bytes)==0?
            (mgmt?management:data).transmit({bytes,length},!firmwareEncryption,headerLength,mgmt || !authorized()):Error::Invalid;
        mbuf_freem(packet);if(node)ieee80211_release_node(&radio,node);
        if(result!=Error::None){fail(result);return;}
    }
    if(management.pending() || data.pending())ensureFastWatchdog();
}
void ItlMld::drainSupplicantOutput() {
    if(esr.quiet!=MldLink::Invalid || !authorized() || externalEapol.pending())return;
    for(unsigned budget=0;budget<128 && data.pending()<254;++budget) {
        mbuf_t packet=ifq_dequeue(&radio.ic_if.if_snd);if(!packet)break;
        const auto length=mbuf_pkthdr_len(packet);
        const bool copied=length<=sizeof(ethernetScratch) && mbuf_copydata(packet,0,length,ethernetScratch)==0;
        mbuf_freem(packet);if(!copied)continue;
        // With WMM negotiated (sta->wme) every MSDU is a QoS Data frame on
        // TID 0 (AC_BE), the TID of the single data queue, numbered in that
        // TID's own sequence space as mac80211 does; otherwise non-QoS data
        // shares the management sequence counter.
        const int tid=legacyLink.negotiation.qosData()?0:-1;
        const uint16_t sequence=tid>=0?resources.qosSequence:radio.ic_bss->ni_txseq;
        const auto size=SupplicantData::transmit({ethernetScratch,length},ml.selected?resources.local:legacyLink.local,
            ml.selected?resources.peer:legacyLink.peer,
            sequence,externalSecurity,keys,txScratch,sizeof(txScratch),tid);
        if(!size){if(radio.ic_if.netStat)++radio.ic_if.netStat->outputErrors;continue;}
        if(tid>=0)resources.qosSequence=static_cast<uint16_t>((sequence+1)&0xfff);else ++radio.ic_bss->ni_txseq;
        // Authorized data is not HIGH_PRI (mld/tx.c:563-571).
        const auto result=data.transmit({txScratch,size},!externalSecurity.secured(),tid>=0?26:24,false);
        if(result!=Error::None){fail(result);return;}
    }
    if(data.pending())ensureFastWatchdog();
    // Ring full with MSDUs still queued: the next TX report re-arms txTimer.
    if(data.pending()>=254 && ifq_len(&radio.ic_if.if_snd))++txRingBlocked;
}
void ItlMld::receive(Bytes packet) {
    if(policyBlocked() || packet.size<64 || keys.faulted())return;
    const auto *frame=packet.data+64;
    if(packet.size>64 && (frame[0]&0x0f)!=0 && (frame[0]&0x0f)!=8)return; // control/extension frames
    // RxFrame.hpp: Linux iwl_mld_build_rx_skb drops the alignment pad after
    // the MAC header *and* the security header, and the trailing MIC/CRC.
    RxMpdu mpdu;
    const auto layout=rxMpdu(packet,txScratch,sizeof(txScratch),mpdu);
    if(layout!=RxLayout::Ok){if(layout!=RxLayout::BadStatus)++rxStats.drops[RxDropLayout];return;}
    const unsigned actual=mpdu.length;
    if(supplicantChannel.bound() && externalAuth.selected()) {
        const unsigned rxFrequency=six::rxFrequency(packet.data[7],packet.data[42]);
        const bool affiliate=partner.added && (resources.active&partner.specBit()) &&
                             ml.info.links[partner.specId].frequency==rxFrequency;
        auto &rxLink=affiliate?partner:legacyLink;
        const auto *beaconPeer=rxLink.profileIndex?rxLink.profileTransmitter:rxLink.peer;
        const bool protectedBeacon=ml.selected && mlKeys.beaconProtection() && actual>=36 &&
            frame[0]==0x80 && !memcmp(txScratch+10,beaconPeer,6) && !memcmp(txScratch+16,beaconPeer,6);
        if(protectedBeacon && (keyFence.pending() || ((mpdu.status>>24)&31)!=rxLink.stationId ||
            !rxLink.integrityKeys.receiveBeacon({txScratch,actual},mpdu.status)))return;
        // A connected scan reports unprotected beacons/probe responses to the
        // owner only. net80211 never sees them, so ic_bss is not modified.
        if(scanning && !(frame[1]&IEEE80211_FC1_PROTECTED) && (protectedBeacon || !(mpdu.status&0x700)))
            reportScanFrame(packet,actual);
        // All authentication frames go to the sole userspace owner. In
        // particular, never pass SAE into the legacy Open System-only parser.
        // #673 the band from the descriptor (iwl_mld_fill_rx_status_band_freq):
        // 6 GHz channel numbers overlap the 2.4/5 GHz ones.
        const unsigned channel=packet.data[42];
        const unsigned frequency=six::rxFrequency(packet.data[7],channel);
        BSSupplicantDisconnected loss={};
        if(!externalAssociation.associated() && !(bigsurf::u32(packet.data+12)&0x700) && peerDisconnect({txScratch,actual},frequency,externalAuth.request().frequency,
                          radio.ic_myaddr,externalAuth.request().bssid,loss)) {
            connectionLost(loss,frequency);return;
        }
        if(externalAssociation.associated() && (affiliate || frequency==(ml.selected?ml.info.links[legacyLink.specId].frequency:externalAssociation.request().frequency))) {
            // The AP's beacons: mac80211's beacon signal average (LINK).
            if(actual>=36 && txScratch[0]==0x80 && !(txScratch[1]&IEEE80211_FC1_PROTECTED) &&
               !memcmp(txScratch+10,beaconPeer,6) && !memcmp(txScratch+16,txScratch+10,6)) {
                const unsigned a=packet.data[40],b=packet.data[41];const unsigned energy=!a?b:!b?a:(a<b?a:b);
                if(ml.emlsr) {
                    esr.lastBeacon[rxLink.specId]=monotonicMilliseconds();
                    if(!affiliate)esr.primaryQbss=Emlsr::beaconLoad({txScratch+36,actual-36});
                }
                if(ml.reconfig) {
                    auto announcement=[&](Bytes ies) {
                        const auto previous=ml.removing?ml.removeAt:UINT64_MAX;
                        if(ml.announcement(ies,monotonicMilliseconds(),bigsurf::u16(txScratch+32)) &&
                           ml.removing && ml.removeAt<previous)armWatchdog();
                    };
                    if(rxLink.profileIndex)
                        multipleBssid.associatedProfile({txScratch,actual},rxLink.profileIndex,rxLink.peer,announcement);
                    else announcement({txScratch+36,actual-36});
                }
                if(partner.added) {
                    MultiLinkScan::parameterChanges({txScratch+36,actual-36},ml.info.ap.address,rxLink.specId,
                        [&](unsigned id,uint8_t count){esr.reported(id,rxLink.specId,count);});
                    observeMlSwitch({txScratch+36,actual-36},packet.data[42],rxLink);
                }
                if(energy)rxLink.signal.beacon(-static_cast<int32_t>(energy));
                return;
            }
            const bool pmf=externalSecurity.managementProtected();
            if(pmf && keyFence.pending())return;
            // The private management API validates link addresses. Preserve
            // multicast bytes for BIP and normalize only a known unicast STA.
            if(ml.selected && actual>=24 && !(txScratch[4]&1) &&
               (txScratch[0]==0xa0 || txScratch[0]==0xc0 || txScratch[0]==0xd0) && (mpdu.status&4)){
                if(((mpdu.status>>24)&31)!=rxLink.stationId)return;
                if(!memcmp(txScratch+4,resources.local,6))memcpy(txScratch+4,rxLink.local,6);
                if(!memcmp(txScratch+10,resources.peer,6))memcpy(txScratch+10,rxLink.peer,6);
                if(!memcmp(txScratch+16,resources.peer,6))memcpy(txScratch+16,rxLink.peer,6);
            }
            size_t managementLength=0;bool managementVerified=false;
            const auto managementResult=SupplicantManagement::receive({txScratch,actual},bigsurf::u32(packet.data+12),pmf,
                rxLink.local,rxLink.peer,keys,rxLink.integrityKeys,managementReceive,sizeof(managementReceive),
                managementLength,managementVerified);
            if(managementResult==SupplicantManagement::Rx::Drop)return;
            if(managementResult==SupplicantManagement::Rx::Unprotected) {
                // Droppable, like a frame lost on the air (SupplicantChannel::offer).
                supplicantChannel.offer(BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT,managementReceive,managementLength,frequency,0,-127,ml.selected?rxLink.specId+1U:0);
                return;
            }
            if(managementResult==SupplicantManagement::Rx::Accepted) {
                if(peerDisconnect({managementReceive,managementLength},frequency,frequency,
                                  rxLink.local,rxLink.peer,loss)){
                    memcpy(loss.peer,externalAssociation.request().bssid,6);
                    connectionLost(loss,externalAssociation.request().frequency);
                }
                // Block Ack action frames belong to the kernel (mac80211
                // ieee80211_process_addba_request/_delba), never the SME. A
                // PMF association accepts them only CCMP-protected.
                else if(ml.reconfig &&
                        managementReceive[0]==0xd0 && managementLength>=26 &&
                        managementReceive[24]==37 && managementReceive[25]==12)
                    setupResponse({managementReceive,managementLength},rxLink.specId,managementVerified);
                else if(managementReceive[0]==0xd0 && managementLength>=26 && managementReceive[24]==3) {
                    if(!pmf || managementVerified)blockAckAction({managementReceive,managementLength});
                }
                // Without PMF, 802.11k/v actions arrive plain (flags 0), as
                // mac80211 passes them to cfg80211_rx_mgmt.
                else if(managementReceive[0]==0xd0 && managementVerified)
                    supplicantChannel.offer(BS_SUPPLICANT_EVENT_MGMT_RX,managementReceive,managementLength,frequency,1,-127,ml.selected?rxLink.specId+1U:0);
                else if(managementReceive[0]==0xd0 && !pmf && (managementReceive[24]==5 || managementReceive[24]==10))
                    supplicantChannel.offer(BS_SUPPLICANT_EVENT_MGMT_RX,managementReceive,managementLength,frequency,0,-127,ml.selected?rxLink.specId+1U:0);
                return;
            }
            if(keyFence.pending()){++rxStats.drops[RxDropKeyFence];return;}
            // Data and EAPOL: duplicate filter and block-ack reordering in
            // descriptor order, then delivery (Linux mld/rx.c:2020-2165).
            // Never enter the legacy kernel EAPOL/handshake parser.
            receiveData(txScratch,actual,bigsurf::u32(packet.data+12),bigsurf::u32(packet.data+16),packet.data[4],packet.data[3],
                        bigsurf::u32(packet.data+36));
            return;
        }
        const auto association=externalAssociation.response({txScratch,actual},frequency,radio.ic_myaddr,this,commitSupplicantAssociation,
            [](void *context,const SupplicantAssociation::Negotiated &response){
                auto *self=static_cast<ItlMld *>(context);
                return !self->ml.selected || self->ml.response(response.elements,response.aid,self->ownCapabilities());
            });
        // A malformed response is the peer's frame, not a firmware fault: drop it
        // (as mac80211 does) and let the SME time the association out.
        if(association==SupplicantAssociation::Response::Malformed){++malformedAssociationResponses;
            controller->setProperty("MalformedAssociationResponses",malformedAssociationResponses,32);return;}
        if(association==SupplicantAssociation::Response::FirmwareFailure){fail(Error::Firmware);return;}
        if(association==SupplicantAssociation::Response::Associated || association==SupplicantAssociation::Response::Rejected) {
            // A rejection keeps the authentication; give the SME a fresh budget
            // to retry after the AP's comeback time.
            if(association==SupplicantAssociation::Response::Rejected){radio.ic_state=IEEE80211_S_AUTH;externalAuthTicks=30;ensureFastWatchdog();}
            // Uses the reserve; refused only if the owner stopped draining,
            // then counted and left to the SME's association timeout.
            supplicantChannel.push(BS_SUPPLICANT_EVENT_ASSOC_FRAME,txScratch,actual,frequency);
            return;
        }
        // Reserve-backed; a refusal is counted and the SAE/auth retransmission
        // or SME timeout recovers, as for a frame lost on the air.
        if(!externalAssociation.active() && externalAuth.accepts({txScratch,actual},frequency,radio.ic_myaddr))
            supplicantChannel.push(BS_SUPPLICANT_EVENT_AUTH_FRAME,txScratch,actual,frequency);
        return;
    }
    const bool protectedFrame=frame[1]&IEEE80211_FC1_PROTECTED;
    if(protectedFrame) {
        if(!radio.ic_bss || !keys.receive({txScratch,actual},bigsurf::u32(packet.data+12),
                                        radio.ic_bss->ni_bssid,radio.ic_myaddr))return;
    } else if(bigsurf::u32(packet.data+12)&0x700)return;
    reportScanFrame(packet,actual);
    // #673 net80211's channel table cannot hold a 6 GHz channel: its frames
    // reach the owner and its BSS cache only, never net80211's node table.
    if(six::rxSixGhz(packet.data[7]))return;
    mbuf_t buffer=controller->allocatePacket(actual);if(!buffer)return;
    if(mbuf_copyback(buffer,0,actual,txScratch,MBUF_DONTWAIT)!=0){mbuf_freem(buffer);return;}
    auto *node=ieee80211_find_rxnode(&radio,reinterpret_cast<const ieee80211_frame *>(frame));
    if(!node){mbuf_freem(buffer);return;}
    const unsigned a=packet.data[40],b=packet.data[41];const unsigned energy=!a?b:!b?a:(a<b?a:b);
    ieee80211_rxinfo info={};info.rxi_rssi=energy<100?100-static_cast<int>(energy):0;info.rxi_chan=packet.data[42];info.rxi_tstamp=bigsurf::u32(packet.data+44);
    if(protectedFrame)info.rxi_flags|=IEEE80211_RXI_HWDEC;
    ieee80211_input(&radio.ic_if,buffer,node,&info);ieee80211_release_node(&radio,node);
    if(radio.ic_if.iface)radio.ic_if.iface->flushInputQueue();
}
// One data MPDU from the associated AP (txScratch holds header + payload,
// descriptor padding and trailing MIC/CRC removed). Linux mld/rx.c:2020-2165
// order: duplicate filter (iwl_mld_is_dup), reorder (iwl_mld_reorder), then
// delivery, where the PN is checked as mac80211 does after the driver.
void ItlMld::receiveData(uint8_t *p,size_t size,uint32_t status,uint32_t reorder,uint8_t amsduInfo,uint8_t macFlags2,uint32_t rate) {
    if(size<24 || (p[0]&0x0c)!=0x08){++rxStats.drops[RxDropForeign];return;}
    const bool mldUnicast=ml.selected && !(p[4]&1);
    const bool found=status&4;
    auto *owner=rxOwner(status,p+10);
    if(!owner){++rxStats.drops[RxDropForeign];return;}
    // Keep on-air addresses through reordering. Firmware may omit STA_FOUND,
    // in which case the transmitter still identifies the affiliated station.
    if(memcmp(p+10,owner->peer,6) && (!mldUnicast || !found || memcmp(p+10,resources.peer,6))){
        ++rxStats.drops[RxDropForeign];return;
    }
    const bool qos=p[0]&0x80,noData=p[0]&0x40,group=p[4]&1;
    if(qos && size<26){++rxStats.drops[RxDropLayout];return;}
    if(!noData)owner->negotiation.rxRate=rate;
    if(ml.emlsr && !noData && (amsduInfo&0x7f)<=1)esr.count(false,owner==&partner,1,monotonicMilliseconds());
    // Hardware de-aggregated A-MSDU subframe: the MAC header is copied with
    // A-MSDU Present still set (mvm rxmq.c:2351-2361 clears it the same way).
    if(qos && (macFlags2&ba::MacFlags2Amsdu))p[24]&=static_cast<uint8_t>(~0x80U);
    bool samePn=false;
    if(!noData && !group &&
       !blockAck.duplicates.accept(qos?p[24]&15U:8U,bigsurf::u16(p+22),(p[1]&8)!=0,amsduInfo,macFlags2,samePn)){
        ++rxStats.drops[RxDropDuplicate];return;
    }
    if(qos && !noData && !group) {
        auto deliver=[this](Bytes frame,uint32_t frameStatus,bool same){deliverData(frame,frameStatus,same);};
        const auto result=blockAck.reorder.reorder(reorder,status,p[24]&15,amsduInfo,macFlags2,{p,size},samePn,
                                                   monotonicMilliseconds(),deliver);
        if(blockAck.reorder.stored())ensureFastWatchdog();
        if(result==ba::Result::Drop)++rxStats.drops[RxDropReorder];
        if(result!=ba::Result::Pass)return;
    }
    deliverData({p,size},status,samePn);
}
void ItlMld::deliverData(Bytes frame,uint32_t status,bool samePn) {
    if(!enabled || esr.lost || lossPending || policyBlocked() || keys.faulted() || keyFence.pending() || !externalAssociation.associated()){
        ++rxStats.drops[RxDropNotReady];return;
    }
    const bool mldUnicast=ml.selected && !(frame.data[4]&1);
    auto *owner=rxOwner(status,frame.data+10);
    if(!owner){++rxStats.drops[RxDropForeign];return;}
    if(mldUnicast && (!memcmp(frame.data+10,owner->peer,6) || !memcmp(frame.data+4,owner->local,6))){
        if(frame.size>sizeof(mlRxFrame)){++rxStats.drops[RxDropLayout];return;}
        memcpy(mlRxFrame,frame.data,frame.size);
        if(!memcmp(mlRxFrame+10,owner->peer,6))memcpy(mlRxFrame+10,resources.peer,6);
        if(!memcmp(mlRxFrame+4,owner->local,6))memcpy(mlRxFrame+4,resources.local,6);
        frame={mlRxFrame,frame.size};
    }
    CcmpKeys view(resources.pairwise,owner->groupKeys);
    const auto *own=mldUnicast?resources.local:owner->local;
    const auto *bssid=mldUnicast?resources.peer:owner->peer;
    const uint32_t frequency=ml.selected?ml.info.links[owner->specId].frequency:externalAssociation.request().frequency;
    bool encrypted=false;
    const auto length=SupplicantEapol::receive(frame,status,own,bssid,view,eapolReceive,sizeof(eapolReceive),encrypted);
    if(length) {
        // EAPOL for the current association uses the reserve, so scan and
        // management floods never displace it. Refused only when the owner
        // has not drained 32 events; then it is counted (RxDropEapolQueue and
        // SupplicantEventDropsEapolRx) and the authenticator's EAPOL-Key
        // retransmission recovers it, as for an over-the-air loss, instead
        // of a runtime fault that would end the association.
        if(!supplicantChannel.push(BS_SUPPLICANT_EVENT_EAPOL_RX,eapolReceive,length,frequency,encrypted?1U:0U,-127,ml.selected?owner->specId+1U:0))
            ++rxStats.drops[RxDropEapolQueue];
        else ++rxStats.eapol;
        return;
    }
    auto input=[this,owner,mldUnicast,status,frame](Bytes ethernet) {
        if(!radio.ic_if.iface){++rxStats.drops[RxDropNoInterface];return;}
        mbuf_t buffer=controller->allocatePacket(static_cast<UInt32>(ethernet.size));if(!buffer){++rxStats.drops[RxDropAllocation];return;}
        if(mbuf_copyback(buffer,0,ethernet.size,ethernet.data,MBUF_DONTWAIT)!=0){mbuf_freem(buffer);++rxStats.drops[RxDropAllocation];return;}
        // itlwm's form: queue, then flush, so IONetworkInterface accounts the
        // packets and bytes in its input deltas (Ipkts/Ibytes).
        radio.ic_if.iface->inputPacket(buffer,static_cast<UInt32>(ethernet.size),IONetworkInterface::kInputOptionQueuePacket);
        if(radio.ic_if.netStat)++radio.ic_if.netStat->inputPackets;
        radio.ic_if.iface->flushInputQueue();
        // kit107 (429281e): the driver IONetworkStats inputPackets counted
        // (ioreg IONetworkStatsKey) but netstat Ipkts/Ibytes stayed 0, as
        // Opkts is dlil's own count, not the driver's: on this macOS the
        // interface does not turn driver deltas into ifnet input statistics.
        // Credit the ifnet directly, once per delivered frame.
        if(auto ifp=radio.ic_if.iface->getIfnet())ifnet_stat_increment_in(ifp,1,static_cast<uint32_t>(ethernet.size),0);
        ++rxStats.delivered;
        if(mldUnicast && (frame.data[1]&0x40)) {
            if(status&4)++esr.delivered[owner->specId];
            auto &loss=esr.beaconExit;
            if(ml.emlsr) {
                const auto now=monotonicMilliseconds();
                esr.lastPayload[owner->specId]=now;
                if(!partner.added && loss.removedMs && !loss.survivorPayloadMs && owner->specId==loss.kept)
                    loss.survivorPayloadMs=now;
            }
        }
    };
    if(frame.size>=26 && frame.data[0]==0x88 && (frame.data[24]&0x80)) {
        // A whole A-MSDU the hardware did not split: mac80211 de-aggregates
        // it in software (ieee80211_amsdu_to_8023s).
        controller->setProperty("UndeaggregatedAmsdus",++undeaggregatedAmsdus,32);
        if(!externalData.receiveAmsdu(frame,status,own,bssid,externalSecurity,view,ethernetScratch,sizeof(ethernetScratch),input))
            ++rxStats.drops[RxDropData+static_cast<unsigned>(externalData.lastDrop)];
        return;
    }
    const auto ethernetLength=externalData.receive(frame,status,own,bssid,externalSecurity,view,
                                                   ethernetScratch,sizeof(ethernetScratch),samePn);
    if(ethernetLength)input({ethernetScratch,ethernetLength});
    else ++rxStats.drops[RxDropData+static_cast<unsigned>(externalData.lastDrop)];
}
// mac80211 ieee80211_process_addba_request / ieee80211_process_delba for the
// associated AP. TX block-ack agreements are firmware-owned (TX_AMPDU_SETUP_IN_HW).
void ItlMld::blockAckAction(Bytes frame) {
    if(!enabled || !legacyLink.queuesReady || !radio.ic_bss || !externalAssociation.associated() || frame.size<26)return;
    const Bytes body={frame.data+24,frame.size-24};
    auto deliver=[this](Bytes released,uint32_t releasedStatus,bool same){deliverData(released,releasedStatus,same);};
    auto remove=[this](uint8_t tid){return removeBaid(tid);};
    const auto generation=supplicantChannel.generation();
    auto healthy=[&](){return enabled && !lossPending && generation==supplicantChannel.generation();};
    if(body.data[1]==2) {
        // Only the originator's DELBA ends one of our RX sessions; a
        // recipient DELBA concerns a firmware TX session. No frame is sent.
        ba::Delba request;
        if(!request.parse(body) || !request.initiator)return;
        const auto result=blockAck.stop(request.tid,remove,deliver);
        if(result!=Error::None && healthy())fail(result);
        return;
    }
    ba::AddbaRequest request;
    if(body.data[1]!=0 || !request.parse(body))return;
    // The response needs the management queue to itself (its TX report has
    // no other owner). A busy queue leaves the request unanswered; the AP
    // retries it.
    if(policyBlocked() || blockAck.txPending || management.pending())return;
    auto add=[this](uint8_t tid,uint16_t ssn,uint16_t window,uint8_t &baid){return addBaid(tid,ssn,window,baid);};
    ba::Decision decision;
    blockAck.limit=legacyLink.negotiation.associated && legacyLink.negotiation.peer.he?ba::HeWindow:ba::HtWindow;
    const auto result=blockAck.request(request,legacyLink.negotiation.associated && legacyLink.negotiation.peer.aggregation(),
        (legacyLink.negotiation.peer.htInfo&ht::HtDelayedBa)!=0,monotonicMilliseconds(),add,remove,deliver,decision);
    if(!healthy())return;
    if(result!=Error::None){fail(result);return;}
    const bool protect=externalSecurity.managementProtected() && keys.managementKey();
    const uint16_t window=decision.status==ba::StatusSuccess?decision.window:(request.window?request.window:blockAck.limit);
    uint8_t addba[33];
    const auto size=ba::addbaResponse(addba,radio.ic_myaddr,radio.ic_bss->ni_bssid,radio.ic_bss->ni_txseq++,protect,
        request.token,decision.status,request.tid,decision.amsdu,decision.immediate,window,decision.timeout);
    const auto sent=transmitBlockAck(addba,size,protect);
    if(sent!=Error::None && healthy())fail(sent);
}
Error ItlMld::transmitBlockAck(const uint8_t *frame,size_t size,bool protect) {
    blockAck.txPending=true;
    const auto result=transmitRobust({frame,size},protect);
    if(result!=Error::None)blockAck.txPending=false;
    else ensureFastWatchdog();
    return result;
}
// agg.c:411-465 iwl_mld_start_ba_in_fw: the response carries the BAID.
Error ItlMld::addBaid(uint8_t tid,uint16_t ssn,uint16_t window,uint8_t &baid) {
    uint8_t request[ba::BaidPayload];ba::baidAdd(request,resources.pairwise.stationMask,tid,ssn,window);
    uint8_t reply[8]={};size_t size=sizeof(reply);
    controller->setProperty("LastFirmwareCommand",(unsigned(ba::BaidConfiguration.group)<<8)|ba::BaidConfiguration.opcode,32);
    const auto result=transport->send(ba::BaidConfiguration,{request,sizeof(request)},reply,size);
    controller->setProperty("LastFirmwareCommandError",static_cast<unsigned>(result),32);
    if(result!=Error::None)return result;
    if(!ba::baidResponse({reply,size},baid))return Error::Invalid;
    if(tid<8)esr.baStations[tid]=resources.pairwise.stationMask;
    return Error::None;
}
// agg.c:387-409 iwl_mld_stop_ba_in_fw.
Error ItlMld::removeBaid(uint8_t tid) {
    uint8_t request[ba::BaidPayload];ba::baidRemove(request,resources.pairwise.stationMask,tid);
    const auto result=command(ba::BaidConfiguration,request,sizeof(request));
    if(result==Error::None && tid<8)esr.baStations[tid]=0;
    return result;
}
void ItlMld::blockAckRelease(uint8_t baid,uint16_t nssn) {
    auto *session=blockAck.reorder.session(baid);if(!session)return;
    auto deliver=[this](Bytes frame,uint32_t status,bool same){deliverData(frame,status,same);};
    blockAck.reorder.release(*session,nssn,deliver,monotonicMilliseconds());
}
void ItlMld::releaseReorder() {
    auto deliver=[this](Bytes frame,uint32_t status,bool same){deliverData(frame,status,same);};
    blockAck.reorder.flush(deliver,monotonicMilliseconds());
}
// Watchdog (100 ms while TX descriptors, reorder holes or sub-second budgets are live, 5 s when idle):
// TX queue progress watchdog, reorder safety net, ADDBA inactivity timeout and the
// rate/aggregation/TX registry properties.
void ItlMld::serviceLink() {
    if(!enabled || lossPending)return;
    // Linux pcie/gen1_2/tx.c:703-720 iwl_txq_stuck_timer: a queue holding
    // frames without reclaim progress for wd_timeout (BZ IWL_LONG_WD_TIMEOUT,
    // 10 s) is a firmware failure (NMI, then restart). Here: a recoverable
    // timeout fault, recorded as tx-queue-stuck.
    {
        if(txProgress.observe(data.stats.completed,data.pending(),monotonicMilliseconds())) {
            controller->setProperty("TxQueueStuck",++txQueueStalls,32);
            controller->setProperty("LastTimeoutSource","tx-queue-stuck");
            controller->setProperty("TxQueueStuckPending",data.pending(),32);
            fail(Error::Timeout);return;
        }
    }
    if(legacyLink.queuesReady && radio.ic_bss && externalAssociation.associated()) {
        const auto now=monotonicMilliseconds();const auto generation=supplicantChannel.generation();
        auto healthy=[&](){return enabled && !lossPending && generation==supplicantChannel.generation();};
        auto deliver=[this](Bytes frame,uint32_t status,bool same){deliverData(frame,status,same);};
        if(!keyFence.pending() && !policyBlocked())blockAck.reorder.expire(now,200,deliver);
        if(!healthy())return;
        const int tid=blockAck.reorder.idle(now);
        if(tid>=0 && !policyBlocked() && !blockAck.txPending && !management.pending()) {
            // mac80211 ieee80211_rx_ba_timer_expired -> __ieee80211_stop_rx_ba_session:
            // driver RX_STOP, then a recipient DELBA with reason TIMEOUT.
            auto remove=[this](uint8_t t){return removeBaid(t);};
            auto result=blockAck.stop(static_cast<uint8_t>(tid),remove,deliver);
            if(!healthy())return;
            if(result!=Error::None){fail(result);return;}
            ++blockAck.timeouts;
            const bool protect=externalSecurity.managementProtected() && keys.managementKey();
            uint8_t frame[30];
            const auto size=ba::delba(frame,radio.ic_myaddr,radio.ic_bss->ni_bssid,radio.ic_bss->ni_txseq++,protect,
                                      static_cast<uint8_t>(tid),false,ba::ReasonTimeout);
            result=transmitBlockAck(frame,size,protect);
            if(result!=Error::None){if(healthy())fail(result);return;}
        }
    }
    auto &n=legacyLink.negotiation;
    if(n.rxRate!=n.publishedRx) {
        n.publishedRx=n.rxRate;
        const auto r=ht::rateInfo(n.rxRate);
        controller->setProperty("RxRateNFlags",n.rxRate,32);controller->setProperty("RxRateKbps",r.kbps,32);
        controller->setProperty("RxRateFormat",r.format,32);
    }
    if(n.txRate!=n.publishedTx) {
        n.publishedTx=n.txRate;
        const auto r=ht::rateInfo(n.txRate);
        controller->setProperty("TxRateNFlags",n.txRate,32);controller->setProperty("TxRateKbps",r.kbps,32);
        controller->setProperty("TxRateFormat",r.format,32);
    }
    publishEventDrops();
    // RX outcome counters, each published only when it changed.
    for(unsigned i=0;i<RxDropCount;++i)if(rxStats.drops[i]!=rxStats.published[i]) {
        rxStats.published[i]=rxStats.drops[i];controller->setProperty(RxCounters::name(i),rxStats.drops[i],32);
    }
    if(rxStats.delivered!=rxStats.publishedDelivered){rxStats.publishedDelivered=rxStats.delivered;controller->setProperty("RxDelivered",rxStats.delivered,32);}
    if(rxStats.eapol!=rxStats.publishedEapol){rxStats.publishedEapol=rxStats.eapol;controller->setProperty("RxEapolDelivered",rxStats.eapol,32);}
    if(!watchdogTicks) {
        if(ml.emlsr)publishOwnership(authorized());
        const auto &r=blockAck.reorder;
        controller->setProperty("RxBlockAckTids",r.tids(),8);
        controller->setProperty("RxBlockAckStarted",blockAck.started,32);
        controller->setProperty("RxBlockAckDeclined",blockAck.declined,32);
        controller->setProperty("RxBlockAckStopped",blockAck.stopped,32);
        controller->setProperty("RxBlockAckTimeouts",blockAck.timeouts,32);
        controller->setProperty("RxReorderStored",r.stored(),32);
        controller->setProperty("RxReorderDropped",r.dropped,64);
        controller->setProperty("RxReorderOverflow",r.overflow,64);
        controller->setProperty("RxReorderFlushed",r.flushed,64);
        controller->setProperty("TxBlockAckNotifications",blockAck.notifications,32);
        const auto &t=data.stats;
        controller->setProperty("TxDataSubmitted",t.submitted,32);
        controller->setProperty("TxDataCompleted",t.completed,32);
        controller->setProperty("TxDataFailed",t.failed,32);
        controller->setProperty("TxDataBlockAckReclaimed",t.blockAckReclaimed,32);
        controller->setProperty("TxDataRingFull",t.ringFull,32);
        controller->setProperty("TxDataLastStatus",t.lastStatus,32);
        controller->setProperty("TxDataPending",data.pending(),32);
        controller->setProperty("TxDataPendingMax",t.maxPending,32);
        controller->setProperty("TxRingBlocked",txRingBlocked,32);
        controller->setProperty("TxSendQueueLength",ifq_len(&radio.ic_if.if_snd),32);
        controller->setProperty("TxOutputDroppedFull",txOutputDropped[0],32);
        controller->setProperty("TxOutputDroppedNoLink",txOutputDropped[1],32);
        controller->setProperty("TxOutputHeld",txOutputHeld,32);
        controller->setProperty("TxOutputHoldReason",txOutputHoldReason,32);
        // Held MSDUs resume when authorization returns (key, port, policy and
        // query paths re-arm txTimer); re-arm here as well, at most 100 ms late.
        if(authorized() && ifq_len(&radio.ic_if.if_snd))txTimer->setTimeoutMS(0);
        controller->setProperty("TxManagementSubmitted",management.stats.submitted,32);
        controller->setProperty("TxManagementFailed",management.stats.failed,32);
    }
}
// SupplicantChannel refusals per event kind, published when they change.
void ItlMld::publishEventDrops() {
    static const char *const names[19]={"Unknown","State","ScanFrame","ScanDone","Error","AuthFrame","AuthTx","AssocFrame",
        "AssocTx","AssocRequestIes","EapolRx","EapolTx","Disconnected","UnprotectedMgmt","MgmtRx","MgmtTx","Recovery",
        "RegulatoryLoss","RadioOff"};
    for(uint32_t kind=1;kind<19;++kind) {
        const auto count=supplicantChannel.dropped(kind);
        if(count==publishedEventDrops[kind])continue;
        publishedEventDrops[kind]=count;
        char key[64];snprintf(key,sizeof(key),"SupplicantEventDrops%s",names[kind]);
        controller->setProperty(key,count,32);
    }
}
ht::Own ItlMld::ownCapabilities() const {
    auto o=ht::own(nvm.txChains,nvm.rxChains,nvm.sku,ht::vht160Supported(nvm.channels,nvm.count,nvm.sku));
    if(transport) {
        // fw/pnvm.c: reduced_cap_sku from PNVM SKU id B25 (the SKU id the
        // embedded PNVM was selected by is the alive SKU) on this FM RF.
        o.ehtReduced=(transport->aliveInfo().sku[0]&(1U<<25))!=0;
        o.ehtStepUrm=transport->forcedUrm();
    }
    return o;
}
void ItlMld::publishNegotiation() {
    const auto &n=legacyLink.negotiation;const auto &c=n.chandef;
    // HE/EHT once selected; after association only when the AP answered with them.
    const bool he=n.associated?n.peer.he:c.he,eht=n.associated?n.peer.eht:c.eht;
    controller->setProperty("LinkMode",eht?"EHT":he?"HE":c.mode==ht::Mode::Vht?"VHT":c.mode==ht::Mode::Ht?"HT":"legacy");
    controller->setProperty("LinkHeRequested",n.request.he.length!=0);
    controller->setProperty("LinkEhtRequested",n.request.eht.length!=0);
    controller->setProperty("LinkPuncturing",c.punctured,16);
    controller->setProperty("LinkWidthMHz",c.width,32);
    controller->setProperty("LinkControlChannel",c.control,32);
    controller->setProperty("LinkCenterChannel",c.center,32);
    controller->setProperty("LinkWmmRequested",n.request.haveWmm);
    if(!n.associated)return;
    controller->setProperty("LinkQosData",n.peer.wme);
    controller->setProperty("PeerHtCapabilities",n.peer.ht?n.peer.htInfo:0,32);
    controller->setProperty("PeerVhtCapabilities",n.peer.vht?n.peer.vhtInfo:0,32);
    controller->setProperty("PeerRxNss",n.peer.rxNss,32);
    controller->setProperty("PeerBandwidthMHz",n.peer.bandwidth,32);
    controller->setProperty("PeerMaxAmsdu",n.peer.maxAmsdu,32);
    controller->setProperty("LinkProtectionFlags",n.qos.protection,32);
    controller->setProperty("PeerHeRxMcs80",n.peer.he?n.peer.heRxMcs80:0xffffU,32);
    // #671 the AP's EHT <=80 MHz MCS/NSS octets (MCS 0-9, 10-11, 12-13).
    controller->setProperty("PeerEhtMcs80",n.peer.eht?n.peer.ehtMcs[0]|unsigned(n.peer.ehtMcs[1])<<8|unsigned(n.peer.ehtMcs[2])<<16:0xffffffffU,32);
    controller->setProperty("LinkBssColor",n.he.enabled?n.he.color:0xffU,32);
    controller->setProperty("LinkHeFlags",n.he.flags,32);
}
Error ItlMld::sendKey(void *context,const wire::SecurityKey &key) {
    auto *self=static_cast<ItlMld *>(context);
    return self->command(SecurityKey,&key,sizeof(key));
}
int ItlMld::setKey(ieee80211com *ic,ieee80211_node *node,ieee80211_key *key) {
    auto *self=backend(ic);
    if(!self || !self->enabled || !self->legacyLink.queuesReady || self->supplicantChannel.bound())return ENXIO;
    // PMF/IGTK and other cipher suites need their own packet paths. No
    // unverified software fallback for MLD firmware is permitted.
    if(!node || node!=ic->ic_bss || !key || key->k_cipher!=IEEE80211_CIPHER_CCMP ||
       key->k_len!=16 || key->k_id>=4 || key->k_rsc[0]>CcmpKeys::MaxPn || key->k_tsc>=CcmpKeys::MaxPn ||
       (node->ni_flags&IEEE80211_NODE_MFP) || (key->k_flags&IEEE80211_KEY_IGTK))return EOPNOTSUPP;
    const bool group=key->k_flags&IEEE80211_KEY_GROUP;
    if(self->keys.active(key->k_id,group) && !self->keys.matches(key->k_id,group,key->k_key,key->k_len)) {
        // No frame may cross the PTK replacement boundary in the TX queue.
        // EBUSY has async-success semantics in net80211, so return EIO here.
        if(!group && self->data.pending()){self->keys.invalidate();return EIO;}
        if(self->keys.remove(key->k_id,group,self,sendKey)!=Error::None)return EIO;
    }
    const auto result=self->keys.install(key->k_id,group,key->k_key,key->k_len,
                                          key->k_rsc[0],key->k_tsc,self,sendKey);
    if(result!=Error::None)return EIO;
    key->k_flags&=~IEEE80211_KEY_SWCRYPTO;return 0;
}
void ItlMld::deleteKey(ieee80211com *ic,ieee80211_node *,ieee80211_key *key) {
    auto *self=backend(ic);
    if(!self || !key || !self->enabled || !self->legacyLink.queuesReady || self->supplicantChannel.bound())return;
    if(!(key->k_flags&IEEE80211_KEY_GROUP) && self->data.pending()) {
        self->keys.invalidate();return;
    }
    if(key->k_cipher==IEEE80211_CIPHER_CCMP)
        self->keys.remove(key->k_id,(key->k_flags&IEEE80211_KEY_GROUP)!=0,self,sendKey);
    // Failed removal latches a closed port, and the watchdog quiesces DMA.
}
// iwl_mld_add_modify_sta_cmd assigns the affiliate's firmware station ID one firmware
// link bit. Queue/key/BA commands subsequently use the acknowledged station bit.
Error ItlMld::configureStation(MldLink &owner,const ieee80211_node *node,bool associated) {
    if(!node)return Error::Invalid;
    wire::StationConfiguration peer={};peer.id=owner.stationId;peer.linkMask=owner.linkBit();
    memcpy(peer.mldAddress,resources.peer,6);memcpy(peer.linkAddress,owner.peer,6);
    peer.associationId=associated?resources.aid:0;
    peer.mfp=!associated || (supplicantChannel.bound() &&
        externalAssociation.request().security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF);
    memset(peer.packetExtension,7,sizeof(peer.packetExtension));
    if(associated && owner.negotiation.associated)ht::stationFields(peer,owner.negotiation.peer);
    const auto result=command(StationConfiguration,&peer,sizeof(peer));
    if(result==Error::None){
        if(!esr.changing)resources.stationConfigured(owner);
        else owner.stationAdded=true; // Shared masks change after TLC accepts the station.
    }
    return result;
}
Error ItlMld::protectSession(bool awaitStart) {
    const auto &versions=transport->commandVersions();
    if(versions.command(SessionProtection)!=2 || versions.notification(SessionProtectionNotification)!=3)
        return Error::Unsupported;
    wire::SessionProtection protection={};protection.link=legacyLink.fwId;protection.action=1;
    protection.durationTu=900U*1000U/1024U; // Linux MLD association protection
    sessionRequested=true;sessionEndNs=0; // the end time comes from the new Started notification
    if(awaitStart){authenticationPending=true;sessionTicks=10;ensureFastWatchdog();}
    const auto result=command(SessionProtection,&protection,sizeof(protection));
    if(result!=Error::None){sessionRequested=false;if(awaitStart){authenticationPending=false;sessionTicks=0;}}
    return result;
}
Error ItlMld::cancelSession() {
    authenticationPending=false;sessionTicks=0;
    if(!sessionRequested)return Error::None;
    wire::SessionProtection protection={};protection.link=legacyLink.fwId;protection.action=3;
    const auto result=command(SessionProtection,&protection,sizeof(protection));
    if(result==Error::None){sessionRequested=false;sessionEndNs=0;}
    return result;
}
void ItlMld::armWatchdog() {
    if(!enabled || !watchdogTimer)return;
    // RX can latch an immediate exit during a command wait on this tick.
    unsigned delay=partner.added && (esr.missed || btLeave)?0:nextWatchdogDelayMS();
    if(ml.removing || ml.responseBy) {
        auto at=ml.removing?ml.removeAt:ml.responseBy;
        if(ml.responseBy && ml.responseBy<at)at=ml.responseBy;
        const auto now=monotonicMilliseconds();
        if(at<=now)delay=0;
        else if(at-now<delay)delay=static_cast<unsigned>(at-now);
    }
    watchdogIdleCadence=(delay==kWatchdogIdleMS);
    watchdogTimer->setTimeoutMS(delay);
}
void ItlMld::ensureFastWatchdog() {
    if(!enabled || !watchdogTimer || !watchdogIdleCadence)return;
    watchdogIdleCadence=false;
    watchdogTimer->setTimeoutMS(mccWork.blocked() || mccWork.pending?0U:kWatchdogFastMS);
}
void ItlMld::watchdogAction(OSObject *owner,IOTimerEventSource *) {
    auto *self=OSDynamicCast(ItlMld,owner);if(!self || !self->enabled)return;
    self->serviceMcc();
    if(!self->enabled)return;
    if(self->policyBlocked()){self->watchdogIdleCadence=false;self->watchdogTimer->setTimeoutMS(kWatchdogFastMS);return;}
    if(self->keys.faulted()){self->fail(Error::Firmware);return;}
    if(self->externalAuth.selected() && self->externalAuthTicks && !--self->externalAuthTicks) {
        // The budget bounds missing firmware reports. If every frame we sent has
        // been reported, the peer simply did not answer (wrong SAE password or
        // group, AP gone, rejected exchange): not a firmware fault. mac80211
        // reports that upward and wpa_supplicant's SME times the exchange out.
        const bool unreported=self->management.pending() || self->externalAssociation.txPending();
        self->controller->setProperty("LastTimeoutSource",unreported?"external-auth-budget":"external-auth-peer-silent");
        self->controller->setProperty("LastTimeoutAuthState",
            (self->externalAuth.ready()?4U:0U)|(self->externalAssociation.active()?8U:0U)|
            (self->externalAssociation.associated()?16U:0U)|(self->management.pending()?64U:0U)|
            (self->sessionRequested?128U:0U)|(self->radio.ic_state<<8),32);
        if(unreported){self->fail(Error::Timeout);return;}
    }
    if(self->authenticationPending && self->sessionTicks && !--self->sessionTicks) {
        self->controller->setProperty("LastTimeoutSource","session-start-wait");
        self->fail(Error::Timeout);return;
    }
    if(self->scanning && self->scanTicks && !--self->scanTicks) {
        // A stuck firmware scan cannot leave all future requests Busy forever.
        // Quiesce DMA rather than reusing a scan UID with unknown ownership.
        self->controller->setProperty("LastTimeoutSource","scan-watchdog");
        self->fail(Error::Timeout);return;
    }
    const bool wasIdle=self->watchdogIdleCadence;
    if(wasIdle)self->watchdogTicks=0;
    if(self->ml.reconfig && !self->supplicantOperations) {
        const auto now=monotonicMilliseconds(),generation=self->supplicantChannel.generation();
        bool lost=self->esr.lost || (self->ml.responseBy && now>=self->ml.responseBy);
        if(!lost && self->ml.refreshPower) {
            self->ml.refreshPower=false;
            lost=self->powerConfigured && self->command(MacPowerTable,&self->activeMacPower,sizeof(self->activeMacPower))!=Error::None;
            if(!lost)self->publishMlEdge("MlLastSetup");
        }
        if(!lost && self->ml.removing && now>=self->ml.removeAt)
            lost=!self->serviceMlRemoval(self->ml.removing,true);
        if(!self->enabled || self->lossPending || generation!=self->supplicantChannel.generation())return;
        if(lost) {
            BSSupplicantDisconnected loss={};loss.reason=4;loss.source=2;
            const auto &request=self->externalAssociation.request();
            memcpy(loss.peer,request.bssid,6);self->connectionLost(loss,request.frequency);return;
        }
    }
    if(self->ml.emlsr)self->serviceEmlsr();
    self->serviceLink();
    if(!self->enabled)return;
    if(wasIdle || ++self->watchdogTicks==10) {
        self->watchdogTicks=0;ieee80211_watchdog(&self->radio.ic_if);
    }
    self->armWatchdog();
}
void ItlMld::notification(CommandId id,Bytes bytes) {
    // Startup notifications are meaningful before enabled is published, too.
    if(id.group==MccChubNotification.group && id.opcode==MccChubNotification.opcode){queueMcc(bytes);return;}
    if(id.group==CriticalTemperatureNotification.group && id.opcode==CriticalTemperatureNotification.opcode) {
        CriticalTemperature report;
        const bool valid=report.parse(bytes,transport->commandVersions().notification(id));
        controller->setProperty("CriticalTemperaturePayloadValid",valid);
        if(valid) {
            controller->setProperty("CriticalTemperatureCelsius",report.celsius,32);
            controller->setProperty("CriticalTemperatureSensors",report.sensors,32);
            controller->setProperty("CriticalTemperatureScheme",report.scheme,32);
        }
        fail(Error::Thermal);return;
    }
    if(id.group==TemperatureNotification.group && id.opcode==TemperatureNotification.opcode) {
        TemperatureReport report;
        if(report.parse(bytes,transport->commandVersions().notification(id))) {
            controller->setProperty("TemperatureCelsius",report.celsius,32);
            controller->setProperty("TemperatureThresholdIndex",report.threshold,32);
        }
        return;
    }
    if(id.group==9 && id.opcode==0xff) {
        if(!sleeping && !lossPending && transport->commandVersions().notification(id)==1)bluetoothProfile(bytes);
        return;
    }
    if(!enabled || lossPending)return;
    if(ml.emlsr && ((id.group==5 && id.opcode==0xf3) || (id.group==3 && id.opcode==0xf7))){
        emlsrNotification(id,bytes,transport->commandVersions().notification(id));return;
    }
    if(id.group==TrafficLoad::Notification.group && id.opcode==TrafficLoad::Notification.opcode) {
        // iwl_mld_handle_stats_oper_notif: the air time of the selected
        // firmware link since the previous
        // notification. One that arrives outside an association measures no
        // link of ours and is ignored.
        if((externalAssociation.associated() || radio.ic_state==IEEE80211_S_RUN) &&
           TrafficLoad::versionSupported(transport->commandVersions().notification(id)) && legacyLink.load.update(bytes,legacyLink.fwId)) {
            if(ml.emlsr && transport->commandVersions().notification(id)==4)esr.statistics(bytes,legacyLink.phyId,legacyLink.negotiation.chandef.width);
            controller->setProperty("TrafficLoadPercent",legacyLink.load.percent(),32);
            controller->setProperty("TrafficLoadUpdates",legacyLink.load.updates(),32);
        }
        return;
    }
    if(id.group==5 && id.opcode==0xf7) {
        // mld/tlc.c:856-890 TLC_MNG_UPDATE_NOTIF: the rate firmware TLC now
        // uses for the reported station. Firmware-built A-MSDU sizes are not
        // used: this driver never builds TX A-MSDUs.
        ht::TlcUpdate update;
        if(update.parse(bytes,transport->commandVersions().notification({5,0xf7})) && (update.flags&1)) {
            if(auto *owner=resources.byStation(update.station))owner->negotiation.txRate=update.rate;
        }
        return;
    }
    if(id.group==MissedBeaconsNotification.group && id.opcode==MissedBeaconsNotification.opcode) {
        if(transport->commandVersions().notification(MissedBeaconsNotification)!=5){fail(Error::Unsupported);return;}
        const auto result=beaconNotification(bytes);
        if(result==BeaconLoss::Malformed){fail(Error::Firmware);return;}
        if(result==BeaconLoss::Lost && radio.ic_state==IEEE80211_S_RUN) {
            if(supplicantChannel.bound() && externalAssociation.associated()) {
                BSSupplicantDisconnected loss={};loss.reason=4;loss.source=2;
                memcpy(loss.peer,externalAssociation.request().bssid,6);
                connectionLost(loss,externalAssociation.request().frequency);
            } else newState(&radio,IEEE80211_S_SCAN,-1);
        }
        return;
    }
    if(id.group==SessionProtectionNotification.group && id.opcode==SessionProtectionNotification.opcode) {
        if(policyBlocked()){mccWork.interrupted=true;return;}
        const auto event=sessionEvent(bytes,legacyLink.fwId);
        if(event==SessionEvent::Malformed){fail(Error::Firmware);return;}
        if(event==SessionEvent::Unrelated)return;
        if(!sessionRequested)return;
        const bool started=event==SessionEvent::Started;
        // Linux stores end_jiffies from the start notification and clears it on end.
        sessionEndNs=started?uptimeNs()+SessionProtectionNs:0;
        if(started && authenticationPending && supplicantChannel.bound() && externalAuth.selected()) {
            authenticationPending=false;sessionTicks=0;externalAuth.protectedSessionStarted();
            const auto result=transmitSupplicantAuth();if(result!=Error::None)fail(result);
        } else if(started && authenticationPending && requested==IEEE80211_S_AUTH) {
            authenticationPending=false;sessionTicks=0;
            stackNewState(&radio,IEEE80211_S_AUTH,requestedArgument);
        } else if(!started) {
            sessionRequested=false;
            if(supplicantChannel.bound() && externalAuth.selected()) {
                // Linux iwl_mld_handle_session_prot_notif only clears its state
                // when a window ends or is rejected; mac80211's own timers bound
                // the exchange (here externalAuthTicks). Only a window that never
                // started leaves the first authentication frame unsent.
                if(authenticationPending){authenticationPending=false;sessionTicks=0;fail(Error::Timeout);}
                return;
            }
            if(authenticationPending || radio.ic_state==IEEE80211_S_AUTH || radio.ic_state==IEEE80211_S_ASSOC) {
                authenticationPending=false;sessionTicks=0;
                newState(&radio,IEEE80211_S_SCAN,-1);
            }
        }
        return;
    }
    if(id.group==RxQueueSyncNotification.group && id.opcode==RxQueueSyncNotification.opcode) {
        if(!keyFence.complete(bytes) || !transport->suppressRxData(false))fail(Error::Firmware);
    } else if(id.group==0 && id.opcode==0xc1)receive(bytes);
    else if(id.group==ba::FrameRelease.group && id.opcode==ba::FrameRelease.opcode) {
        // agg.c:83-98: firmware reorder timer or progress released up to NSSN.
        ba::Release release;
        if(ba::frameRelease(bytes,release))blockAckRelease(release.baid,release.nssn);
    } else if(id.group==ba::BarFrameRelease.group && id.opcode==ba::BarFrameRelease.opcode) {
        // agg.c:100-151: a BAR moved the window; the BAID must map our
        // station (fw id 0) and the TID, else the notification is dropped.
        ba::Release release;
        if(ba::barRelease(bytes,release)) {
            const auto *session=blockAck.reorder.session(release.baid);
            if(session && session->tid==release.tid && resources.byStation(release.station) && (resources.pairwise.stationMask&(1U<<release.station)))blockAckRelease(release.baid,release.nssn);
        }
    } else if(id.group==ba::CompressedBa.group && id.opcode==ba::CompressedBa.opcode) {
        // tx.c:1383-1418: firmware-aggregated data frames are reclaimed here,
        // not by TX_CMD responses. Malformed or foreign entries are skipped
        // (IWL_FW_CHECK), as Linux does.
        if(transport->commandVersions().notification(ba::CompressedBa)!=7){fail(Error::Unsupported);return;}
        unsigned reclaimed=0;bool anomaly=false;
        const bool parsed=ba::compressedBa(bytes,[&](unsigned queue,uint16_t index) {
            unsigned count=0;
            if(data.reclaimTo(queue,index,count))reclaimed+=count;
            else if(queue==data.identifier())anomaly=true;
        });
        ++blockAck.notifications;
        if(ml.emlsr && parsed && bytes.size>=16) {
            auto *owner=resources.byStation(bytes.data[4]);
            if(owner && owner->stationAdded)esr.count(true,owner==&partner,bigsurf::u16(bytes.data+14),monotonicMilliseconds());
        }
        if(!parsed || anomaly)controller->setProperty("BlockAckReclaimAnomalies",++blockAckReclaimAnomalies,32);
        if(!reclaimed)return;
        if(supplicantChannel.bound() && externalEapol.pending()) {
            BSSupplicantTxResult result={};
            if(!externalEapol.complete(reclaimed,result.cookie) ||
               !supplicantChannel.push(BS_SUPPLICANT_EVENT_EAPOL_TX,reinterpret_cast<const uint8_t *>(&result),
                                       sizeof(result),0,1U,-127,completedLink(bytes.data[4]))){fail(Error::Firmware);return;}
        }
        if(radio.ic_if.netStat)radio.ic_if.netStat->outputPackets+=reclaimed;
        txTimer->setTimeoutMS(0);
    }
    else if(id.group==ScanCompleteNotification.group && id.opcode==ScanCompleteNotification.opcode && scanning) {
        if(transport->commandVersions().notification(ScanCompleteNotification)!=1){fail(Error::Unsupported);return;}
        const auto completion=scanCompletion(bytes,scanUid);
        if(completion==ScanCompletion::Ignore)return;
        scanning=false;scanTicks=0;
        controller->setProperty("LastScanStatus",bytes.data[6],32);
        controller->setProperty("ScanCompletedSequence",scanSubmissions,32);
        const bool aborted=completion==ScanCompletion::Aborted;
        if(aborted)controller->setProperty("ScanAbortCount",++scanAborts,32);
        // ___cfg80211_scan_done: an unaborted first part continues with the
        // 6 GHz part; SCAN_DONE follows the last part, or a part that could
        // not start (no 6 GHz channel left, or the policy now blocks).
        if(supplicantChannel.bound() && sixScan.pending && !aborted && scan(true)==Error::None)return;
        sixScan.end();
        if(connectedScans.finish(monotonicMilliseconds()))publishConnectedScans();
        if(scanFrameDrops>UINT32_MAX-supplicantScanDrops)scanFrameDrops=UINT32_MAX;else scanFrameDrops+=supplicantScanDrops;
        controller->setProperty("ScanFrameDropsTotal",scanFrameDrops,32);
        if(esr.survey) {
            esr.survey=false;esr.select=!aborted;
            if(esr.select)watchdogTimer->setTimeoutMS(0);
            return;
        }
        const auto done=SupplicantScan::completion(supplicantChannel.bound(),static_cast<unsigned>(radio.ic_des_esslen));
        if(done==SupplicantScan::Completion::Report) {
            if(!supplicantChannel.push(BS_SUPPLICANT_EVENT_SCAN_DONE,nullptr,0,0,SupplicantScan::doneFlags(aborted)))
                fail(Error::NoMemory);
        } else if(done==SupplicantScan::Completion::Select)ieee80211_end_scan(&radio.ic_if);
        else controller->setProperty("UnboundScansIdle",++unboundScansIdle,32);
    } else if(id.group==0 && id.opcode==0x1c) {
        unsigned reclaimed=0;bool acknowledged=false;
        const bool managementCompleted=management.complete(bytes,reclaimed,acknowledged);
        // mld/tx.c:1109-1130 and iwl_pcie_reclaim (pcie/gen1_2/tx.c:2377-2398):
        // a response whose index is already at the read pointer (a compressed
        // BA reclaimed past it first), outside the used range, or for another
        // queue frees nothing and is ignored, never a firmware reset.
        if(!managementCompleted && !data.complete(bytes,reclaimed,acknowledged))reclaimed=0;
        if(!reclaimed) {
            controller->setProperty("TxResponsesIgnored",++txResponsesIgnored,32);
            if(bytes.size>=48)controller->setProperty("TxResponseIgnoredLast",
                (static_cast<uint32_t>(bigsurf::u16(bytes.data+36))<<16)|(bigsurf::u32(bytes.data+44)&0xffff),32);
            return;
        }
        if(ml.emlsr && !managementCompleted && bytes.size>=34) {
            auto *owner=resources.byStation(bytes.data[33]>>4);
            if(owner && owner->stationAdded)esr.count(true,owner==&partner,1,monotonicMilliseconds());
        }
        if(!managementCompleted && supplicantChannel.bound() && externalEapol.pending()) {
            BSSupplicantTxResult result={};
            if(!externalEapol.complete(reclaimed,result.cookie) ||
               !supplicantChannel.push(BS_SUPPLICANT_EVENT_EAPOL_TX,reinterpret_cast<const uint8_t *>(&result),
                                       sizeof(result),0,acknowledged?1U:0U,-127,completedLink(bytes.data[33]>>4))){fail(Error::Firmware);return;}
        }
        if(managementCompleted && ml.setupTx) {
            ml.setupTx=false;
            if(reclaimed!=1){fail(Error::Firmware);return;}
        } else if(managementCompleted && blockAck.txPending) {
            // Our ADDBA response or DELBA; sent only on an idle queue.
            blockAck.txPending=false;
            if(reclaimed!=1){fail(Error::Firmware);return;}
        } else if(managementCompleted && externalManagement.pending()) {
            BSSupplicantTxResult result={};
            if(!externalManagement.complete(reclaimed,result.cookie) ||
               !supplicantChannel.push(BS_SUPPLICANT_EVENT_MGMT_TX,reinterpret_cast<const uint8_t *>(&result),
                                       sizeof(result),0,acknowledged?1U:0U,-127,completedLink(bytes.data[33]>>4))){fail(Error::Firmware);return;}
        } else if(managementCompleted && externalDisconnect.pending()) {
            if(!externalDisconnect.complete(reclaimed)){fail(Error::Firmware);return;}
        } else if(managementCompleted && supplicantChannel.bound() && externalAuth.selected()) {
            BSSupplicantTxResult result={};
            const bool association=externalAssociation.txPending();
            const bool complete=association?externalAssociation.complete(reclaimed,result.cookie):externalAuth.complete(reclaimed,result.cookie);
            if(complete && association && externalAssociation.associated())externalAuthTicks=0;
            if(!complete ||
               !supplicantChannel.push(association?BS_SUPPLICANT_EVENT_ASSOC_TX:BS_SUPPLICANT_EVENT_AUTH_TX,reinterpret_cast<const uint8_t *>(&result),
                                        sizeof(result),0,acknowledged?1U:0U)){fail(Error::Firmware);return;}
        }
        if(radio.ic_if.netStat){radio.ic_if.netStat->outputPackets+=reclaimed;if(!acknowledged)radio.ic_if.netStat->outputErrors+=reclaimed;}
        txTimer->setTimeoutMS(0);
    }
}
void ItlMld::fail(Error error) {
    // Diagnostic: the code address that reported this fault (symbolize with the
    // kext's load address from `kmutil showloaded` and atos).
    if(controller) {
        controller->setProperty("LastFaultCaller",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(__builtin_return_address(0))),64);
        // Runtime address of ItlMld::fail (Itanium: a non-virtual member
        // pointer's first word is the function address). Static caller =
        // LastFaultCaller - FailAddress + nm(ItlMld::fail).
        void (ItlMld::*self)(Error)=&ItlMld::fail;uintptr_t words[2]={};
        static_assert(sizeof(self)==sizeof(words),"Itanium member pointer");memcpy(words,&self,sizeof(words));
        controller->setProperty("FailAddress",static_cast<unsigned long long>(words[0]),64);
    }
    // Close traffic immediately, but never reset a key/TX helper from one of
    // its own callbacks. Its outer operation finalizes the transition once.
    // A TX/command callback may observe cancellation before dispatch reaches
    // the thermal mailbox. Preserve the stop reason and its controller holdoff.
    if(transport && transport->consumeThermalFault())error=Error::Thermal;
    // Only a running query gates host work. Anything refused inside that window
    // is not a firmware fault; the deferred service resets the disrupted
    // exchange after it has consumed the newest profile.
    if(mccWork.querying && !mccWork.invalid &&
       (error==Error::NotReady || error==Error::Busy)) {mccWork.interrupted=true;return;}
    const auto milliseconds=monotonicMilliseconds();
    if(error==Error::Thermal) {
        thermalHoldoff.enter(milliseconds);controller->setProperty("ThermalHoldoff",true);
    }
    if(lossPending && error!=Error::Thermal)return;
    if(error==Error::Firmware)logAttachFailure("runtime",transport,controller,true);
    faultGeneration=supplicantChannel.generation();pendingFault=error;
    if(lossPending && faultTransition) {
        // A critical event during another reset extends the holdoff without
        // spending another attempt or turning an unsafe/fatal reset recoverable.
        if(faultRecoverable)pendingRecovery.reason=BS_SUPPLICANT_RECOVERY_THERMAL;
    } else {
        pendingRecovery={};
        const bool boundRecoverable=supplicantChannel.bound() && (enabled || restartAfterFault || startRecoverable) &&
            recoveryBudget.begin(error,faultGeneration,milliseconds,pendingRecovery);
        const bool legacyTopResetRecoverable=!supplicantChannel.bound() && enabled && !sleeping && !radioPower.off() &&
            transport && transport->hasPendingTopResetRequest() &&
            recoveryBudget.begin(error,1ULL,milliseconds,pendingRecovery);
        faultRecoverable=(!transport || !transport->topResetFailed()) &&
            (boundRecoverable || legacyTopResetRecoverable);
    }
    faultTransition=lossPending=true;
    externalSecurity.port(0,keys);
    if(radio.ic_bss)radio.ic_bss->ni_port_valid=0;
    roamHold=false;controller->setLinkStatus(kIONetworkLinkValid);
    mbuf_t packet;while((packet=ifq_dequeue(&radio.ic_if.if_snd)))mbuf_freem(packet);
    controller->setProperty("LastRuntimeFault",static_cast<unsigned>(error),32);
    controller->setProperty("RecoveryBudgetExhausted",recoveryBudget.exhausted());
    if(faultRecoverable) {
        if(recoveryRequests!=UINT64_MAX)++recoveryRequests;
        controller->setProperty("RecoveryRequests",recoveryRequests,64);
        controller->setProperty("RecoveryWindowAttempt",pendingRecovery.attempt,32);
        controller->setProperty("RecoveryState","quiescing");
    }
    if(!supplicantOperations)finishConnectionLoss();else ensureFastWatchdog();
}

// The verified dependency overlay preserves net80211 scan cleanup while
// replacing host channel stepping with firmware all-band scan requests.
void bigsurf_firmware_scan_next(ieee80211com *ic) {
    auto *self=backend(ic);
    if(self && !self->stackScanTransition)ieee80211_new_state(ic,IEEE80211_S_SCAN,-1);
}
