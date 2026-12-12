// SPDX-License-Identifier: BSD-3-Clause
// Run the production ItlMld transitions against host device and network doubles.
// The v1 differential build also runs PHY initialization, NVM reload, the
// management exchange and the TX queues of each driver revision.
#include "Wire.hpp"
#if __has_include("Emlsr.hpp")
#include "Emlsr.hpp"
#define BS_TEST_EMLSR
#endif
#if __has_include("MldResources.hpp")
#include "MldResources.hpp"
#ifdef BS_SUPPLICANT_CAP_ML_ASSOC
#include "MlAssociation.hpp"
#if __has_include("MlRsnKeys.hpp")
#include "MlRsnKeys.hpp"
#endif
#endif
#define BIGSURF_LINK_OWNERS 1
#endif
#include "SupplicantAssociation.hpp"
#include "PlatformFirmware.hpp"
#include "BiosPolicyCommands.hpp"
#include "MccPolicy.hpp"
#include "SupplicantRecovery.hpp"
#include "SupplicantScan.hpp"
#include "SixGhz.hpp"
#include "SupplicantDisconnect.hpp"
#include "SupplicantSecurity.hpp"
#include "SupplicantEapol.hpp"
#include "SupplicantRadio.hpp"
#include "Negotiation.hpp"
#include "BlockAck.hpp"
#include "RxFrame.hpp"
#include "SupplicantData.hpp"
#include "SupplicantRoam.hpp"
#include "SupplicantAuth.hpp"
#include "MultipleBssid.hpp"
#ifdef BS_SUPPLICANT_CAP_ML_DISCOVERY
#include "MultiLinkScan.hpp"
#endif

#include "ManagementIntegrity.hpp"
#include "FirmwareImage.hpp"
#include "../../CNViTopReset.hpp"
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#include <string>
constexpr int IEEE80211_S_SCAN=1,IEEE80211_S_INIT=0,IFF_RUNNING=1,IFF_UP=2,IEEE80211_S_AUTH=2,IEEE80211_S_RUN=4,kIONetworkLinkValid=1,kIONetworkLinkActive=2,IEEE80211_CHAN_PASSIVE=0x80,
    IEEE80211_CHAN_2GHZ=2,IEEE80211_CHAN_5GHZ=4,IEEE80211_CHAN_CCK=8,IEEE80211_CHAN_OFDM=16,IEEE80211_F_AUTO_JOIN=0x400;
#include "TopResetControl.hpp"
using namespace bigsurf;
static unsigned checks=0;
static void check(bool ok,const char *name) {++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);}}
struct Event {std::string kind;CommandId id;std::vector<uint8_t> bytes;unsigned epoch;};
struct Trace {
    std::vector<Event> events;unsigned epoch=1;size_t failAt=0;
    Error record(const char *kind,CommandId id={},const void *bytes=nullptr,size_t size=0) {
        const auto *p=static_cast<const uint8_t *>(bytes);
        events.push_back({kind,id,size?std::vector<uint8_t>(p,p+size):std::vector<uint8_t>{},epoch});
        return events.size()==failAt?Error::Firmware:Error::None;
    }
};
// Minimal host representations of the fields consumed by these member bodies.
using ieee80211_state=int;
struct OSObject {};
static void IOSleep(unsigned) {}
struct HostLoop {bool inGate() const{return true;}};
#define OSDynamicCast(Type, object) static_cast<Type *>(object)
struct IOTimerEventSource {unsigned armed=0,cancelled=0,delay=999;void setTimeoutMS(unsigned ms){++armed;delay=ms;}void cancelTimeout(){++cancelled;}};
struct ieee80211_channel {uint16_t ic_flags=0,ic_freq=0;unsigned number=1;};
struct Rates {uint8_t rs_nrates=0,rs_rates[15]={};};
struct ieee80211_node {
    uint8_t ni_tstamp[8]={},ni_essid[32]={},ni_esslen=0,ni_rssi=0;uint32_t ni_rstamp=0,ni_flags=0;
    ieee80211_channel *ni_chan=nullptr;Rates ni_rates;uint8_t *ni_rsnie_tlv=nullptr;uint32_t ni_rsnie_tlv_len=0;
    uint8_t ni_txrate=0,ni_rsncipher=0,ni_rsngroupcipher=0;uint16_t ni_capinfo=0,ni_intval=100,ni_associd=0,ni_txseq=0;uint8_t ni_dtimperiod=2,ni_bssid[6]={},ni_port_valid=0;
};
using mbuf_t=unsigned;
struct HostPacketQueue {unsigned count=0;};
static unsigned freedPackets=0;
static mbuf_t ifq_dequeue(HostPacketQueue *q){if(!q->count)return 0;--q->count;return 1;}
static void mbuf_freem(mbuf_t){++freedPackets;}
static void mq_purge(HostPacketQueue *q){freedPackets+=q->count;q->count=0;}
// Network interface boundary for delivered Ethernet frames (mbuf ids index
// HostMbufs; 0 is "no mbuf").
static std::vector<std::vector<uint8_t>> hostMbufs(1);
static constexpr int MBUF_DONTWAIT=1;using UInt32=uint32_t;
static int mbuf_copyback(mbuf_t m,size_t offset,size_t length,const void *data,int) {
    if(!m || m>=hostMbufs.size() || offset+length>hostMbufs[m].size())return 1;
    std::memcpy(hostMbufs[m].data()+offset,data,length);return 0;
}
struct IONetworkInterface {enum {kInputOptionQueuePacket=1};};
struct HostIface {
    std::vector<std::vector<uint8_t>> input;unsigned flushes=0,queuedInputs=0;
    void inputPacket(mbuf_t m,UInt32 length,unsigned options=0){queuedInputs+=options&1;input.push_back(std::vector<uint8_t>(hostMbufs[m].begin(),hostMbufs[m].begin()+length));}
    // The driver input count IONetworkInterface sees at each flush.
    std::vector<unsigned> countAtFlush;const unsigned *driverInput=nullptr;
    void flushInputQueue(){++flushes;countAtFlush.push_back(driverInput?*driverInput:0);}
    // ifnet input statistics (netstat Ipkts/Ibytes) credited by the driver.
    unsigned stackPackets=0,stackBytes=0;HostIface *getIfnet(){return this;}
};
using ifnet_t=HostIface *;
static int ifnet_stat_increment_in(ifnet_t i,uint32_t packets,uint32_t bytes,uint32_t errors){i->stackPackets+=packets;i->stackBytes+=bytes;return errors?1:0;}
struct HostNetStat {unsigned inputPackets=0;};
struct HostIf {unsigned if_flags=0;HostPacketQueue if_snd;HostIface *iface=nullptr;HostNetStat *netStat=nullptr;};
static bool failIeSave=false,failIeCopy=false;
static uint8_t candidateIes[BS_SUPPLICANT_MAX_FRAME],liveIes[BS_SUPPLICANT_MAX_FRAME];
enum {IEEE80211_MODE_11G,IEEE80211_MODE_11A};
struct Radio {
    Rates ic_sup_rates[2]={};
    int ic_curmode=0;
    ieee80211_node candidate;
    void ic_node_copy(Radio *,ieee80211_node *dst,const ieee80211_node *src) {
        *dst=*src;
        if(failIeCopy){dst->ni_rsnie_tlv=nullptr;dst->ni_rsnie_tlv_len=0;return;}
        std::memcpy(liveIes,src->ni_rsnie_tlv,src->ni_rsnie_tlv_len);dst->ni_rsnie_tlv=liveIes;
    }
    uint8_t ic_myaddr[6]={2,3,4,5,6,7};int ic_state=IEEE80211_S_AUTH;ieee80211_node *ic_bss=nullptr;
    ieee80211_channel ic_channels[256];HostIf ic_if;unsigned ic_mgt_timer=0;HostPacketQueue ic_mgtq,ic_pwrsaveq;
    void *ic_softc=nullptr;unsigned ic_des_esslen=0,ic_flags=0;uint8_t ic_des_essid[32]={};};
using ieee80211com=Radio;
static ieee80211_node *ieee80211_find_node(Radio *r,const uint8_t *bssid) {
    return !std::memcmp(r->candidate.ni_bssid,bssid,6)?&r->candidate:nullptr;
}
static ieee80211_node *ieee80211_alloc_node(Radio *r,const uint8_t *) {return &r->candidate;}
static int ieee80211_save_ie_tlv(const uint8_t *ie,uint8_t **out,uint32_t *len,uint32_t size) {
    if(failIeSave){*out=nullptr;return 1;}
    std::memcpy(candidateIes,ie,size);*out=candidateIes;*len=size;return 0;
}
static int ieee80211_chan2mode(Radio *,ieee80211_channel *) {return 0;}
static void ieee80211_fix_rate(Radio *,ieee80211_node *,int) {}
constexpr unsigned IEEE80211_F_DOSORT=1,IEEE80211_F_DOFRATE=2,IEEE80211_F_DONEGO=4,IEEE80211_F_DODEL=8,IEEE80211_NODE_TXRXPROT=1;

class ItlMld;
static ItlMld *backend(Radio *radio){return static_cast<ItlMld *>(radio->ic_softc);}
static unsigned ieee80211_chan2ieee(Radio *r,const ieee80211_channel *c) {
    for(unsigned i=0;i<256;++i)if(c==&r->ic_channels[i])return i;
    return c->number;
}
static void ieee80211_channel_init(HostIf *) {}
static uint64_t hostClockMs=100;
static uint64_t monotonicMilliseconds() {return hostClockMs;}
static unsigned stackWatchdogs=0;
static void ieee80211_watchdog(HostIf *) {++stackWatchdogs;}
static constexpr uint16_t channelNumbers[51]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,
    36,40,44,48,52,56,60,64,68,72,76,80,84,88,92,96,100,104,108,112,116,120,124,128,132,136,140,144,
    149,153,157,161,165,169,173,177,181};
static void IOLog(const char *, ...) {}
struct HostController {
    BiosTas wtas; unsigned wtasReads=0;
    mbuf_t allocatePacket(UInt32 length){hostMbufs.push_back(std::vector<uint8_t>(length));return static_cast<mbuf_t>(hostMbufs.size()-1);}
    std::vector<std::pair<std::string,uint64_t>> properties;
    std::vector<std::pair<std::string,std::string>> stringProperties;
    unsigned attachFailureCaptured=0,attachInitRetryPublished=0,attachFailurePublished=0;
    std::vector<int> links;void setLinkStatus(int status) {links.push_back(status);}
    void setProperty(const char *name,uint64_t value,unsigned=0) {properties.push_back({name,value});}
    void setProperty(const char *name,const char *value) {stringProperties.push_back({name,value?value:""});}
    void setProperty(const char *,const void *,unsigned) {}
    void removeProperty(const char *) {}
    OSObject *getProperty(const char *) const {return nullptr;}
    void setProperty(const char *,const OSObject *) {}
};
static std::string lastStringProperty(const HostController &c,const char *name) {
    for(auto it=c.stringProperties.rbegin();it!=c.stringProperties.rend();++it)
        if(it->first==name)return it->second;
    return {};
}
static void loadBiosTas(HostController *controller, uint8_t, BiosTas &tas) {
    ++controller->wtasReads;
    tas = controller->wtas;
}
struct HostTransport {
#ifdef BIGSURF_V1_TRACE
#include "V1Transport.inc"
#endif
    be201::AntennaCapabilities antenna;
    const be201::AntennaCapabilities &antennaCapabilities() const { return antenna; }
    Trace *trace;bool thermal=false,running=false,quarantined=false,present=true,goneAfterStop=false;unsigned depth=0,maxDepth=0;
    be201::StartCounters startCounters;Error startError=Error::Firmware;unsigned startBegins=0,startFinishes=0;
    std::vector<std::pair<bool,Error>> startScript;
    // The last entry is SYSTEM_STATISTICS_CMD, unversioned unless a test sets versions[22].
    uint8_t versions[24]={5,3,2,99,0xfb,3,99,3,0xc8,1,1,10,0xc9,0,99,2,0x9f,1,11,99,0xf,2,99,99};
    std::vector<uint8_t> profile;std::vector<std::vector<uint8_t>> profiles; // per-query replies, consumed first
    std::function<void(CommandId)> inlineNotification;std::function<void()> pumpNotification;
    std::function<Error(CommandId,uint8_t *,size_t &)> reply; // structured response, after the trace
    CommandId delayedCommand={};unsigned ackDelayMs=0;
    bool commandTimedOut=false;
    // A failed stop retains quarantined mappings until a later stop succeeds,
    // and firmware cannot start while they remain (production startFirmware).
    bool stopAndQuiesce() {check(!depth,"DMA stop runs only after synchronous transport helpers unwind");
        running=false;quarantined=trace->record("stop")!=Error::None;if(goneAfterStop)present=false;return !quarantined;}
    void beginFirmwareStart(){++startBegins;}
    void finishFirmwareStart(){++startFinishes;}
    be201::StartCounters &firmwareStartCounters(){return startCounters;}
    bool startFirmwareOnce(){return startFirmware();}
    bool devicePresent() const {return present;}
    bool startFirmware() {
        commandTimedOut=false;
        if(topResetTerminal){startError=Error::NotReady;return false;}
        if(topResetTx.required()) {
            ++topResetPrepares;
            if(!topResetPeerAvailable){startError=Error::Busy;return false;}
            topResetRequired=false;topResetTx.markPrepared(true);topResetPrepared=true;
            topResetTx.record(topResetHandshake);
            ++topResetExecutions;topResetPrepared=false;topResetPending=true;
            if(topResetHandshake!=bigsurf::cnvi::HandshakeResult::Complete) {
                startError=bigsurf::cnvi::productResetCompleted(topResetHandshake)?Error::Firmware:Error::NotReady;
                return false;
            }
        }
        if(!startScript.empty()) {
            const auto next=startScript.front();startScript.erase(startScript.begin());
            const auto tr=trace->record("start");
            // {false, NotReady}: bootFirmware's own stop after the failed start
            // was not acknowledged, so the DMA stays exposed (dmaQuarantined).
            if(!next.first && next.second==Error::NotReady)quarantined=true;
            if(quarantined || !next.first || tr!=Error::None){startError=next.first?Error::Firmware:next.second;return false;}
            ++trace->epoch;running=true;startError=Error::None;return true;
        }
        if(quarantined || trace->record("start")!=Error::None){startError=Error::Firmware;return false;}
        ++trace->epoch;running=true;startError=Error::None;return true;
    }
    Error firmwareStartError() const {return quarantined?Error::NotReady:startError;}
    bigsurf::cnvi::WifiResetTransaction topResetTx;
    bigsurf::cnvi::HandshakeResult topResetHandshake=bigsurf::cnvi::HandshakeResult::Complete;
    bool topResetPeerAvailable=true,peerPublishesDuringWait=false,topResetJoint=true;
    bool topResetPending=false,topResetTerminal=false,topResetRequired=false,topResetPrepared=false,secondFatalOnFinish=false;
    unsigned topResetPrepares=0,topResetExecutions=0,finishTopResetCalls=0,abandonTopResetCalls=0,peerWaitCalls=0;
    bool lastTopResetWifiReady=false;
    void observeTopFatal(uint32_t hw) {
        if(topResetTx.observe(0,hw)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested)topResetRequired=true;
    }
    bool hasPendingTopResetRequest() const {return topResetRequired || topResetTx.required();}
    bool waitTopResetPeer(unsigned) {
        ++peerWaitCalls;
        if(peerPublishesDuringWait)topResetPeerAvailable=true;
        return topResetPeerAvailable;
    }
    Error requestTopReset() {
        if(topResetTerminal || quarantined)return Error::NotReady;
        if(topResetTx.state()!=bigsurf::cnvi::WifiResetTransaction::State::Idle)return Error::Busy;
        if(!topResetPeerAvailable)return Error::NotReady;
        if(!topResetTx.request())return Error::Busy;
        topResetRequired=true;
        return Error::None;
    }
    bool cancelDriverTopReset() {
        abandonTopResetAttempt();
        const bool ok=!topResetTerminal && topResetTx.cancelDriverRequest();
        if(ok)topResetRequired=false;
        return ok;
    }
    bool finishTopReset(bool wifiReady){
        ++finishTopResetCalls;lastTopResetWifiReady=wifiReady;
        if(secondFatalOnFinish){topResetTx.observe(0,bigsurf::cnvi::TopFatalBit);secondFatalOnFinish=false;}
        if(topResetTx.pendingCompletion()) {
            const bool productOk=topResetTx.productComplete();
            const bool follower=topResetTx.followerYielded();
            const bool second=topResetTx.secondFatal();
            topResetTerminal=(!productOk && !follower) || second;
            topResetPending=false;
            const bool usable=topResetTx.finish(wifiReady) && !topResetTerminal;
            topResetTx.setLastJointResult(usable && topResetJoint);
            return usable;
        }
        topResetPending=false;
        topResetTx.setLastJointResult(wifiReady && !topResetTerminal && topResetJoint);
        return wifiReady && !topResetTerminal;
    }
    bool lastTopResetJointSucceeded() const {return !topResetTerminal && topResetTx.lastJointResult();}
    bool abandonTopResetAttempt(){
        ++abandonTopResetCalls;
        if(topResetTx.prepared()){topResetTx.markPrepareFailed();topResetRequired=true;}
        topResetPending=false;topResetPrepared=false;return true;
    }
    bool topResetFailed() const {return topResetTerminal;}
    bool isRunning() const {return running;}
    bool dmaQuarantined() const {return quarantined;}
    uint64_t generation() const {return trace->epoch;}
    bool dispatchPending(){if(pumpNotification)pumpNotification();return true;}
    bool suppressRxData(bool){return true;}
    bool consumeThermalFault() {trace->record("thermal");return thermal;}
#ifdef BS_TEST_EMLSR
    be201::ResourceLimits resourceLimits() const {return {15,4,1,5};}
#endif
    CommandVersions commandVersions() const {
#ifdef BIGSURF_V1_TRACE
        return imageVersions;
#else
        return {versions,6};
#endif
    }
    Error send(CommandId id,Bytes bytes,uint8_t *response,size_t &size,unsigned timeoutMs=1000,uint8_t fallback=99) {
#ifdef BIGSURF_V1_TRACE
        if(!imageVersions.supportsRuntimeCommand(wireCommand(id),fallback))return Error::Unsupported;
        recordCommand(wireCommand(id),bytes,fallback);
        if (id.group==QueueConfiguration.group && id.opcode==QueueConfiguration.opcode) {
            std::memset(response,0,8);put16(response,bytes.data[8]==15?1:2);size=8;return Error::None;
        }
        if (id.group==NvmGetInfo.group && id.opcode==NvmGetInfo.opcode) {
            size=28+4*18;std::memset(response,0,size);put32(response+8,0xf);
            put32(response+12,3);put32(response+16,3);put32(response+24,18);
            for(unsigned i=0;i<18;++i)put32(response+28+4*i,0x60f);return Error::None;
        }
#endif
        if (id.group == SarOffsetMapping.group && id.opcode == SarOffsetMapping.opcode &&
            !commandVersions().supportsRuntimeCommand(id, fallback)) return Error::Unsupported;
        if(commandTimedOut)return Error::Timeout;
        ++depth;if(depth>maxDepth)maxDepth=depth;
        auto result=trace->record("command",id,bytes.data,bytes.size);
        if(id.group==delayedCommand.group && id.opcode==delayedCommand.opcode && ackDelayMs>timeoutMs) {
            commandTimedOut=true;
            --depth;
            return Error::Timeout;
        }
        if(inlineNotification)inlineNotification(id);
        if(reply && result==Error::None)result=reply(id,response,size);
        if(id.opcode==MccUpdate.opcode) {
            // Default reply applies JP/4, so the US/CA CHUB vectors below are real
            // changes; duplicateChub covers a repeat of the applied country.
            if(!profiles.empty()) {
                check(size>=profiles.front().size(),"bounded queued MCC fake reply");
                std::memcpy(response,profiles.front().data(),profiles.front().size());size=profiles.front().size();
                profiles.erase(profiles.begin());
            } else if(profile.empty()) {std::memset(response,0,size);put16(response+4,0x504a);response[16]=4;put32(response+20,1);put32(response+24,9);size=28;}
            else {check(size>=profile.size(),"bounded MCC fake reply");std::memcpy(response,profile.data(),profile.size());size=profile.size();}
        }
        --depth;return result;
    }
};
#ifdef BIGSURF_V1_TRACE
#include "V1Queue.inc"
#else
struct HostQueue {
    Trace *trace;const char *name,*releaseName;
    Error create(HostTransport *,unsigned station,unsigned tid) {
        const uint8_t payload[]={static_cast<uint8_t>(station),static_cast<uint8_t>(tid)};
        return trace->record(name,{},payload,sizeof(payload));
    }
    uint32_t stationMask=1;
    uint32_t stations() const{return stationMask;}
    void stationsChanged(uint32_t value){stationMask=value;}
    unsigned inFlight=0;
    unsigned pending() const{return inFlight;}
    Error transmit(Bytes bytes,bool,unsigned,bool=true){return trace->record(name,{},bytes.data,bytes.size);}
    void releaseAfterStop(bool stopped) {if(stopped)inFlight=0;const uint8_t value=stopped;trace->record(releaseName,{},&value,1);}
    // Production MldTxQueue::remove refuses a queue with frames in flight.
    std::string removeName=std::string("remove-")+name;
    Error remove(){if(inFlight)return Error::Busy;return trace->record(removeName.c_str());}
};
#endif
struct HostKeys : CcmpKeys {
    Trace *trace;bool materialPresent=false;
#ifdef BIGSURF_LINK_OWNERS
    HostKeys(Trace *t,Bank &ptk,Bank &gtk):CcmpKeys(ptk,gtk),trace(t){}
#else
    explicit HostKeys(Trace *t):trace(t){}
#endif
    void reset(){CcmpKeys::reset();materialPresent=false;trace->record("keys-reset");}
};
struct HostReset {void reset(){}};
struct HostSecurity : SupplicantSecurity {
    bool open=false;
    Error port(unsigned value,const CcmpKeys &keys){const auto error=SupplicantSecurity::port(value,keys);open=error==Error::None && value;return error;}
    void reset(){SupplicantSecurity::reset();open=false;}
};
struct HostHoldoff {bool held=false;bool blocked(uint64_t) {return held;}void enter(uint64_t){held=true;}};
struct AttachFailureRecord {bool valid=false;};
static void captureAttachFailure(const char *,HostTransport *transport,HostController *controller,AttachFailureRecord &out) {
    check(transport && transport->isRunning(),"attach failure captured while transport is still live before stop");
    out.valid=true;
    if(controller)++controller->attachFailureCaptured;
}
static void publishAttachInitRetry(const AttachFailureRecord &record,HostController *controller) {
    check(record.valid,"attach init retry failure published from captured record");
    if(controller)++controller->attachInitRetryPublished;
}
static void publishAttachFailure(const AttachFailureRecord &record,HostController *controller,bool runtime=false) {
    check(record.valid,"attach failure published from captured record");
    if(!runtime && controller)++controller->attachFailurePublished;
}
static void logAttachFailure(const char *,HostTransport *,HostController *controller,bool runtime=false) {
    if(!runtime && controller)++controller->attachFailurePublished;
}
using HostChannel=SupplicantChannel;
#ifdef BIGSURF_V1_TRACE
using HostAuth=SupplicantAuth;
using HostAssociation=SupplicantAssociation;
constexpr auto IEEE80211_S_ASSOC=3,IEEE80211_F_RSNON=8,IEEE80211_CIPHER_CCMP=4,IEEE80211_CIPHER_NONE=0;
#else
struct HostAuth {SupplicantAuth production;Error stage(const BSSupplicantAuth &req,const uint8_t *address){auto result=production.stage(req,address);if(result==Error::None){chosen=true;value=req;}return result;}bool chosen=false;BSSupplicantAuth value={};void reset(){chosen=false;production.reset();}bool selected() const {return chosen;}bool ready() const{return chosen;}const BSSupplicantAuth &request() const{return value;}};
struct HostAssociation {bool connected=false;void reset(){connected=false;}bool associated() const {return connected;}bool active() const{return connected;}bool txPending() const{return pendingTx;}bool pendingTx=false;Bytes frame() const{static const uint8_t bytes[28]={};return {bytes,sizeof(bytes)};}BSSupplicantAssociate value={};const BSSupplicantAssociate &request() const {return value;}};
#endif
class ItlMld : public OSObject {
public:
    Trace trace;HostController owner;HostController *controller=&owner;
    HostTransport device;HostTransport *transport=&device;
    HostQueue management{&trace,"management-queue","release-management"},data{&trace,"data-queue","release-data"};
#ifdef BIGSURF_LINK_OWNERS
#ifdef BS_SUPPLICANT_CAP_ML_ASSOC
    MlAssociation ml;
#ifdef BS_SUPPLICANT_CAP_ML_KEYS
#ifdef BS_TEST_EMLSR
    bigsurf::MldLink partner;
    ieee80211_node partnerNode={};
    bigsurf::Emlsr esr;
    bool nonCdb=false,btActive=false;
    bigsurf::Error changeEmlsr(bool enter,bool handoff=false);
    bigsurf::Error emlsrMasks(bool expand,const bigsurf::MldLink &keep);
    bigsurf::Error deactivateAffiliate(bigsurf::MldLink &,const ieee80211_node *);
    bigsurf::Error removeAffiliate(bool keepPartner);
    void emlsrNotification(bigsurf::CommandId,bigsurf::Bytes,unsigned);
    bigsurf::BeaconLoss beaconNotification(bigsurf::Bytes);
#ifdef BS_SUPPLICANT_CAP_ML_RECONFIG
    bigsurf::Error buildMlProfile(unsigned,const BSMlCandidate &,bigsurf::Bytes,bool,const BSSupplicantAssociate &);
    bigsurf::Error restoreMlLink(const BSMlRestore &);
    void setupResponse(bigsurf::Bytes,unsigned,bool);
    void observeMlSwitch(bigsurf::Bytes,unsigned,const bigsurf::MldLink &);
    bool serviceMlRemoval(uint16_t,bool);
    bool applyMlRegulatory();
    void publishMlEdge(const char *);
    bool queueMlChange(unsigned,unsigned,bigsurf::Bytes);
    bool prepareAffiliate(unsigned,const bigsurf::RoamCandidates::Entry *);
    void channelPermissions(bigsurf::ht::Permission *,bigsurf::ht::Policy &,bigsurf::ht::Band);
    void bluetoothProfile(bigsurf::Bytes);
    bool btLeave=false;
#endif
    void serviceEmlsr();
    bigsurf::MldLink *rxOwner(uint32_t status,const uint8_t *transmitter);
#endif
    MlRsnKeys mlKeys;
    Error transmitRobust(Bytes,bool);
    Error mlKeySupplicant(const BSMlKey &);
    Error finishKey(const BSSupplicantKey &,Error);
#endif
    void selectCapabilities(ht::Link &,Bytes,unsigned,ht::Band);
#endif
    MldResources resources;MldLink legacyLink;
    HostKeys keys{&trace,resources.pairwise,legacyLink.groupKeys};
    bool &station=legacyLink.queuesReady,&phy=legacyLink.phyBound;
    ht::Link &negotiation=legacyLink.negotiation;TrafficLoad &trafficLoad=legacyLink.load;
    LinkSignal &linkSignal=legacyLink.signal;IntegrityKeys &integrityKeys=legacyLink.integrityKeys;
    uint8_t &profileIndex=legacyLink.profileIndex,(&profileTransmitter)[6]=legacyLink.profileTransmitter;
    void publishOwnership(bool);
#else
    // The differential trace also compiles the original single-link member bodies.
    HostKeys keys{&trace};bool station=false,phy=false;
    ht::Link negotiation;TrafficLoad trafficLoad;LinkSignal linkSignal;IntegrityKeys integrityKeys;
    uint8_t profileIndex=0,profileTransmitter[6]={};
#endif
    HostHoldoff thermalHoldoff;HostChannel supplicantChannel;HostAssociation externalAssociation;
    Radio radio;wire::Nvm nvm;BiosPower biosPower;BiosSar biosSar;BiosPpag biosPpag;bool antennaVendorApproved=false;uint8_t response[4096]={};
    bool scanning=false,sessionRequested=false,authenticationPending=false,watchdogIdleCadence=false;uint64_t sessionEndNs=0;bool sessionAmple() const {return sessionRequested && sessionEndNs;}
    bool enabled=true,lossPending=false,scanQueued=false;unsigned supplicantOperations=0;
    MccDeferred mccWork;MccRestartIntent mccRestart;uint32_t mccDuplicateChubs=0,mccPolicySequence=0,scanSubmissions=0;HostAuth externalAuth;
    IOTimerEventSource stateClock,txClock,watchdogClock;
    IOTimerEventSource *stateTimer=&stateClock,*txTimer=&txClock,*watchdogTimer=&watchdogClock;
    IOTimerEventSource roamClock,*roamTimer=&roamClock;RoamCandidates roamCandidates{std::malloc,[](void *p,size_t){std::free(p);}};
    uint8_t roamPrevious[6]={};bool roamPreviousValid=false,roamTeardown=false,roamHold=false;uint32_t roamHoldExpiries=0;
    MultipleBssid multipleBssid;
#ifdef BS_SUPPLICANT_CAP_ML_DISCOVERY
    bigsurf::MultiLinkScan multiLinkScan;
#endif
    uint8_t txScratch[4096]={},mlRxFrame[4096]={};uint32_t roamReplays=0;
#ifdef BS_SUPPLICANT_CAP_ML_ASSOC
    const RoamCandidates::Entry *selectedBss(const uint8_t *,unsigned,const uint8_t *,unsigned,RoamCandidates::Use use=RoamCandidates::Use::Single) const;
#else
    const RoamCandidates::Entry *selectedBss(const uint8_t *,unsigned,const uint8_t *,unsigned) const;
#endif
    Error roamSupplicant(const BSSupplicantRoam &);
#ifdef BS_SUPPLICANT_CAP_ML_ASSOC
    Error authenticateSupplicant(const BSSupplicantAuth &,const BSMlPeer *ap=nullptr);
#else
    Error authenticateSupplicant(const BSSupplicantAuth &);
#endif
#ifdef BIGSURF_V1_TRACE
    Error transmitSupplicantAuth();
#ifdef BS_SUPPLICANT_CAP_ML_ASSOC
    Error associateSupplicant(const BSSupplicantAssociate &,const BSMlSetup *setup=nullptr,uint16_t *refused=nullptr);
#else
    Error associateSupplicant(const BSSupplicantAssociate &);
#endif
    static Error commitSupplicantAssociation(void *,const SupplicantAssociation::Negotiated &);
#else
    Error transmitSupplicantAuth(){return Error::None;}
#endif
    void reportScanFrame(Bytes,unsigned);
    uint32_t roamInPlaceCount=0,roamRestartCount=0;Error roamInPlace();void clearSupplicantState();Error removeBaid(uint8_t);
    void publishLink(bool);static void roamAction(OSObject *,IOTimerEventSource *);void linkStatus(BSSupplicantLink &) const;
    unsigned sessionTicks=0,scanTicks=0,externalAuthTicks=0,watchdogTicks=0;Error fault=Error::None;
    static constexpr unsigned kWatchdogFastMS=100,kWatchdogIdleMS=5000;
    bool fastWatchdogNeeded() const {
        return policyBlocked() ||
               data.pending()!=0 ||
               management.pending()!=0 ||
               radio.ic_mgt_timer!=0 ||
               (externalAuth.selected() && externalAuthTicks!=0) ||
               (authenticationPending && sessionTicks!=0) ||
               (scanning && scanTicks!=0) ||
               blockAck.reorder.stored()!=0;
    }
    unsigned nextWatchdogDelayMS() const {
        if(mccWork.blocked() || mccWork.pending)return 0;
        return fastWatchdogNeeded()?kWatchdogFastMS:kWatchdogIdleMS;
    }
    void armWatchdog();
    void ensureFastWatchdog();
    BSSupplicantDisconnected loss={};unsigned lossFrequency=0;
    ItlMld(){
#ifdef BIGSURF_LINK_OWNERS
        const be201::ResourceLimits limits{15,4,1,5};
        check(resources.reserveLink(legacyLink,0,0,limits) && resources.reserveStation(legacyLink,limits),"reserve v1 IDs");
        std::memcpy(resources.local,radio.ic_myaddr,6);std::memcpy(legacyLink.local,radio.ic_myaddr,6);
#endif
        device.trace=&trace;radio.ic_softc=this;mccWork.reset(true);mccWork.valid=true;mccWork.starting=false;}
    bool policyBlocked() const{return mccWork.blocked() || lossPending;}
    bool authorized() const{return enabled && !policyBlocked() && externalAssociation.associated() &&
#ifdef BS_SUPPLICANT_CAP_ML_KEYS
        (ml.selected?externalSecurity.authorized(keys):externalSecurity.open);
#else
        externalSecurity.open;
#endif
    }
    bool attached=true,faultTransition=false,faultRecoverable=false,restartAfterFault=false,startRecoverable=false;
    int (*stackNewState)(Radio *,int,int)=nullptr;
    BSSupplicantScan externalScan={};
#ifdef BS_SUPPLICANT_CAP_ML_DISCOVERY
    BSMlProbeTarget externalProbe={};
    bool mlResponseSeen=false;
    uint16_t mlResponseLinks=0;
#endif
    HostSecurity externalSecurity;
    SupplicantData externalData;HostReset externalManagement;
    uint8_t eapolReceive[BS_SUPPLICANT_MAX_EAPOL+8]={},ethernetScratch[4096]={};RxCounters rxStats;uint32_t undeaggregatedAmsdus=0;
    void receiveData(uint8_t *,size_t,uint32_t,uint32_t,uint8_t,uint8_t,uint32_t);void deliverData(Bytes,uint32_t,bool);SupplicantEapol externalEapol;RxKeyFence keyFence;SupplicantDisconnect externalDisconnect;
    HostLoop hostLoop;HostLoop *loop=&hostLoop;
    // Production negotiation and block-ack state types; the reorder pool is
    // a smaller instantiation of the same template.
    ht::Regulatory regulatoryWidths;ba::Agreements<4> blockAck;
    // Transport boundary: no PNVM reduced-SKU bit and no forced URM here.
    ht::Own ownCapabilities() const {return ht::own(nvm.txChains,nvm.rxChains,nvm.sku,ht::vht160Supported(nvm.channels,nvm.count,nvm.sku));}
    unsigned reorderReleases=0,linkServices=0;
    void releaseReorder(){++reorderReleases;}
    void serviceLink(){++linkServices;}
#include "ItlMldOperationProduction.inc"
    Error portSupplicant(const BSSupplicantPort &);Error deauthenticateSupplicant(const BSSupplicantDeauthenticate &);
    Error drainSupplicantData();
    BSSupplicantDisconnected pendingLoss={};
    BSSupplicantRecovery pendingRecovery={};Error pendingFault=Error::None;uint64_t faultGeneration=0;
    bool disable(bool=true);bool powerDown();void powerUp();Error enable();bool sleeping=false,resumeEnable=false;void connectionLost(BSSupplicantDisconnected,uint32_t);void finishConnectionLoss();void finishSupplicantOperation();
    RecoveryBudget recoveryBudget;uint64_t recoveryRequests=0;
    Error keySupplicant(const BSSupplicantKey &);Error eapolSupplicant(const BSSupplicantEapol &);
    static Error beforeSupplicantKey(void *);static Error afterSupplicantKey(void *);static Error sendKey(void *,const wire::SecurityKey &);
    Error command(CommandId,const void *,size_t,uint8_t=99,unsigned=1000);
    Error queryMcc(uint16_t,uint8_t,bool=false);void queueMcc(Bytes);void serviceMcc();void regulatoryDisconnect();
    uint32_t supplicantScanDrops=0;Error scanSupplicant(const BSSupplicantScan *request=nullptr
#ifdef BS_SUPPLICANT_CAP_ML_DISCOVERY
        ,const BSMlProbeTarget *probe=nullptr
#endif
    );
    static void watchdogAction(OSObject *,IOTimerEventSource *);
    static void stateAction(OSObject *,IOTimerEventSource *);static int newState(ieee80211com *,ieee80211_state,int);
    bool stackScanTransition=false;int requested=IEEE80211_S_INIT,requestedArgument=0;
    unsigned scanUid=0;wire::ScanRequest scanScratch={};
    six::Band sixBand;six::Scan sixScan;
    // #673 production 6 GHz channel table and node lookup.
    ieee80211_channel sixChannels[six::Count]={};bool nodeChannel(const ieee80211_node *,unsigned &,ht::Band &);
    ht::Permission sixPermissions[234]={};uint32_t sixRefusals=0;unsigned negotiationPublished=0;
    void publishNegotiation(){++negotiationPublished;}void negotiate(ieee80211_node *,unsigned,ht::Band);
    Error scan(bool=false);void abortScan();
    ScanCadence connectedScans;
    uint32_t scanTypeCounts[4]={},scanDisconnectAborts=0,scanUnreported=0,scanFrameDrops=0;
    void requestStatistics(bool);void scanStopped();void publishConnectedScans();
    bool attachFirmware();
    std::vector<Error> phyScript;
    std::vector<uint32_t> phyTopFatalHw;
#ifdef BIGSURF_V1_TRACE
    Error initializePhy();Error loadNvm();
#else
    Error initializePhy() {
        if(!phyTopFatalHw.empty()) {
            const uint32_t hw=phyTopFatalHw.front();phyTopFatalHw.erase(phyTopFatalHw.begin());
            if(hw)device.observeTopFatal(hw);
        }
        if(!phyScript.empty()) {
            const auto next=phyScript.front();phyScript.erase(phyScript.begin());
            const auto tr=trace.record("initialize-phy");
            return tr!=Error::None?tr:next;
        }
        return trace.record("initialize-phy");
    }
    Error loadNvm() {return trace.record("load-nvm");}
#endif
    RadioPower radioPower;Error activateRuntime(bool=false);
    bool powerConfigured=false;uint16_t devicePowerFlags=0;
    wire::MacPower activeMacPower={};const char *publishedPowerSave=nullptr;
    void publishPowerSave();
    Error radioSupplicant(const BSSupplicantRadio &);void radioStatus(BSSupplicantRadioStatus &) const;
    void fail(Error);
    Error configureRuntime();Error mac(unsigned,bool);
#ifdef BIGSURF_LINK_OWNERS
    Error link(MldLink &,const ieee80211_node *,wire::LinkPhase);
    Error link(wire::LinkPhase phase){return link(legacyLink,radio.ic_bss,phase);}
    Error configureRates(const MldLink &,const ieee80211_node *);
    Error configureStation(MldLink &,const ieee80211_node *,bool);
#else
    Error link(wire::LinkPhase);Error configureRates();Error configureStation(bool);
#endif
    Error authenticate();Error restartRuntime();Error associate();
    Error protectSession(bool awaitStart=true);Error cancelSession();
};
#ifdef BIGSURF_V1_TRACE
#include "V1InitProduction.inc"
#endif
#include "ItlMldLinkProduction.inc"
#include "ItlMldBss.hpp"
#ifdef BS_TEST_EMLSR
#include "ItlMldEmlsr.hpp"
#ifdef BS_SUPPLICANT_CAP_ML_RECONFIG
#include "ItlMldReconfiguration.hpp"
#endif
#endif

struct Fixture {
    ItlMld m;ieee80211_channel channel;ieee80211_node node;
    explicit Fixture(bool fiveGhz=false) {
        channel.ic_flags=1;channel.ic_freq=2412;
        if(fiveGhz){channel.number=36;channel.ic_freq=5180;}
        node.ni_chan=&channel;node.ni_capinfo=fiveGhz?0x400:0x420;node.ni_associd=0xc123;
        // Distinct basic-rate sets exercise the production basicRates helper:
        // 2 Mbps on 2.4 GHz, 54 Mbps on 5 GHz (plus mandatory lower rates).
        const uint8_t two[]={2,0x84,11,22,12,24,48},five[]={12,24,48,0xec};
        node.ni_rates.rs_nrates=fiveGhz?sizeof(five):sizeof(two);
        std::memcpy(node.ni_rates.rs_rates,fiveGhz?five:two,node.ni_rates.rs_nrates);
        const uint8_t bssid[]={0x10,0x11,0x12,0x13,0x14,0x15};std::memcpy(node.ni_bssid,bssid,6);
        m.radio.ic_bss=&node;m.nvm.txChains=m.nvm.rxChains=1;m.nvm.count=1;m.nvm.channels[0]=9;
    }
};
static void vhtBeacon(std::vector<uint8_t> &v,uint16_t htMode) {
    const uint8_t htcap[28]={45,26,0xef,0x09,0x1b,0xff,0xff};v.insert(v.end(),htcap,htcap+28);
    uint8_t htop[24]={61,22,36,5};put16(htop+4,htMode);v.insert(v.end(),htop,htop+24);
    uint8_t vhtcap[14]={191,12};put32(vhtcap+2,0x0f8b69b2);put16(vhtcap+6,0xfffa);put16(vhtcap+10,0xfffa);v.insert(v.end(),vhtcap,vhtcap+14);
    const uint8_t vhtop[7]={192,5,1,42,0,0xfc,0xff};v.insert(v.end(),vhtop,vhtop+7);
    const uint8_t wmm[26]={221,24,0,0x50,0xf2,2,1,1,0x81,0,0x03,0xa4,0,0,0x27,0xa4,0,0,0x42,0x43,0x5e,0,0x62,0x32,0x2f,0};
    v.insert(v.end(),wmm,wmm+26);
}

#ifdef BIGSURF_V1_TRACE
#include "V1AssociationTrace.inc"
#else
static bool isCommand(const Event &e,CommandId id) {return e.kind=="command" && e.id.group==id.group && e.id.opcode==id.opcode;}
static void expectKinds(const Trace &trace,const std::vector<std::string> &kinds) {
    check(trace.events.size()==kinds.size(),"exact operation count");
    for(size_t i=0;i<kinds.size();++i)check(trace.events[i].kind==kinds[i],"production operation order");
}
// Independent byte offsets/literals from pinned fw/api/mac-cfg.h. Comparing all
// 208 bytes catches accidental nonzero HE/EHT/reserved fields and extra masks.
// Independent Linux model of iwl_mld_change_link_in_fw (mld/link.c:268-417)
// with byte offsets from fw/api/mac-cfg.h:682-731. Every MODIFY carries the
// full snapshot whatever its mask. ac[] at offset 60, 8 bytes each: fw AC
// BK,BE,VI,VO with mac80211 non-QoS defaults cw 15/1023, aifs 2, txop 0 and
// fifos_mask BIT(IWL_BZ_EDCA_TX_FIFO_*) = 1,2,4,8; ac[4] zero.
struct LinuxLink {uint32_t mask,phy,active,cck,ofdm,preamble,slot,bi,dtim;};
static std::vector<uint8_t> linuxLinkModify(const LinuxLink &l) {
    std::vector<uint8_t> p(208);put32(p.data(),2);put32(p.data()+12,l.phy);
    const uint8_t address[]={2,3,4,5,6,7};std::memcpy(p.data()+16,address,6);
    put32(p.data()+24,l.mask);put32(p.data()+28,l.active);put32(p.data()+36,l.cck);put32(p.data()+40,l.ofdm);
    put32(p.data()+44,l.preamble);put32(p.data()+48,l.slot);
    for(unsigned ac=0;ac<4;++ac){put16(p.data()+60+ac*8,15);put16(p.data()+62+ac*8,1023);p[64+ac*8]=2;p[65+ac*8]=static_cast<uint8_t>(1U<<ac);}
    put32(p.data()+136,l.bi);put32(p.data()+140,l.dtim);
    return p;
}
// phase 0 ADD, 1 bind, 2 activate, 3 associated, 4 interface-open ERP.
static std::vector<uint8_t> expectedLink(unsigned phase,bool fiveGhz=false) {
    if(phase==0) {
        std::vector<uint8_t> p(208);put32(p.data(),1);put32(p.data()+12,0xff);
        const uint8_t address[]={2,3,4,5,6,7};std::memcpy(p.data()+16,address,6);return p;
    }
    // Fixture BSS: beacon interval 100, DTIM period 2; 2.4 GHz basic 2 Mbps ->
    // CCK 3 + OFDM 6/12/24; 5 GHz basic 6/12/24/54 -> OFDM 0x95, CCK 0xf.
    const uint32_t cck=fiveGhz?15:3,ofdm=fiveGhz?0x95:0x15;
    // Interface open: ERP_PREAMBLE|ERP_SLOT|ERP_CTS_PROT -> RATES|PROTECT on
    // the unbound link (phy 0xff): no channel context, so no rates, bi 0.
    if(phase==4)return linuxLinkModify({6,0xff,0,0,0,0,0,0,0});
    // assign_vif_chanctx: basic rates and beacon_int already set from the BSS,
    // ERP still reset (long preamble/slot), DTIM period not yet known.
    if(phase==1)return linuxLinkModify({2,0,0,cck,ofdm,0,0,100,0});
    if(phase==2)return linuxLinkModify({1,0,1,cck,ofdm,0,0,100,0});
    // Associated: ALL & ~(ACTIVE|EHT), HE stripped -> 0x5e; capability ERP.
    return linuxLinkModify({0x5e,0,1,cck,ofdm,fiveGhz?0u:1u,1,100,200});
}
// Independent literals from pinned mld/phy.c:136-176 and fw/api/phy-ctxt.h:
// legacy 20 MHz chandef, no AP/SBB chandef and no NPCA: PHY_BAND_24 (1) or
// PHY_BAND_5 (0), IWL_PHY_CHANNEL_MODE20 (0), ctrl_pos 0, lmac/SBB/puncture/DSP
// zero and secondary_ctrl_chnl_loc = ctrl_pos ^ IWL_PHY_CTRL_POS_ABOVE (4).
static std::vector<uint8_t> linuxPhy(uint32_t action,unsigned channel) {
    std::vector<uint8_t> p(32);put32(p.data()+4,action);put32(p.data()+8,channel);p[12]=channel<=14?1:0;p[28]=4;
    return p;
}
// mld/iface.c:214-271 for a non-MLD BSS station without HE ACK_EN: type
// FW_MAC_TYPE_BSS_STA (5), MLD filters ACCEPT_GRP|ACCEPT_BEACON (0xc) until
// associated, then ACCEPT_GRP (4) with is_assoc/assoc_id; nic_not_ack 1.
// Known deviation: Linux also sets client.data_policy COEX_HIGH_PRIORITY_ENABLE
// (offset 44) on the associated MODIFY until authorization; BigSurf sends 0.
static std::vector<uint8_t> linuxMac(uint32_t action,bool associated,uint16_t aid=0) {
    std::vector<uint8_t> p(56);put32(p.data()+4,action);put32(p.data()+8,5);
    const uint8_t address[]={2,3,4,5,6,7};std::memcpy(p.data()+12,address,6);
    put32(p.data()+20,associated?4:0xc);put32(p.data()+32,1);p[36]=associated;put16(p.data()+40,aid);
    return p;
}
// fw/api/power.h:iwl_mac_power_cmd v3 as mld/power.c:iwl_mld_power_build_cmd
// fills it at add_interface for an unassociated station under the CAM device
// power already sent (0x77 flags 0): MAC id 0, flags 0, keep alive 25 s floor,
// 100 ms RX/TX data timeouts (constants.h), no LPRX/DTIM skip/uAPSD.
static std::vector<uint8_t> linuxMacPower() {
    std::vector<uint8_t> p(20);put16(p.data()+6,25);put32(p.data()+8,100000);put32(p.data()+12,100000);
    return p;
}
// fw/dbg.c:2459-2481: WIDE_ID(LONG_GROUP, LDBG_CONFIG_CMD 0xf6) carrying
// DEBUG_TOKEN_CONFIG_TYPE 0x2B and IWL_FW_DBG_CONFIG_TOKEN 0x00010001.
static std::vector<uint8_t> linuxDisableDebugAsserts() {
    std::vector<uint8_t> p(8);put32(p.data(),0x2b);put32(p.data()+4,0x00010001);return p;
}
static bool isDebugToken(const Event &e) {
    return e.kind=="command" && e.id.group==1 && e.id.opcode==0xf6 && e.bytes==linuxDisableDebugAsserts();
}
static bool lastProperty(const HostController &c,const char *name,uint64_t &value) {
    for(auto i=c.properties.rbegin();i!=c.properties.rend();++i)if(i->first==name){value=i->second;return true;}
    return false;
}
// Linux order (mac80211.c:671-720 then 1131-1221): MAC ADD, LINK ADD, MAC power,
// ..., first ACTIVE LINK MODIFY. True only if the exact power payload sits in
// that window.
static bool powerBeforeActivation(const std::vector<Event> &events) {
    bool linkAdded=false,power=false;
    for(const auto &e:events) {
        if(isCommand(e,LinkConfiguration) && e.bytes.size()==208) {
            if(u32(e.bytes.data())==1){linkAdded=true;power=false;continue;}
            if(u32(e.bytes.data()+24)&1)return power;
        }
        if(isCommand(e,MacPowerTable))power=linkAdded && e.bytes==linuxMacPower();
    }
    return false;
}
static void checkLink(const Event &event,unsigned phase,bool fiveGhz=false) {
    check(isCommand(event,LinkConfiguration),"LINK_CONFIG command id");
    check(event.bytes==expectedLink(phase,fiveGhz),"complete phase-specific LINK_CONFIG v8 payload");
}
static void checkAuthentication(const ItlMld &m,size_t offset=0,bool fiveGhz=false) {
    const auto &e=m.trace.events;
    check(e.size()==offset+8,"authentication has exactly eight operations");
    check(isCommand(e[offset],PhyContext),"PHY precedes binding");
    check(e[offset].bytes==linuxPhy(1,fiveGhz?36:1),"complete legacy PHY_CONTEXT v6 payload");
    checkLink(e[offset+1],1,fiveGhz);checkLink(e[offset+2],2,fiveGhz);
    check(isCommand(e[offset+3],StationConfiguration),"station follows activation");
    check(isCommand(e[offset+4],RateConfiguration),"TLC follows station");
    check(e[offset+5].kind=="management-queue" && e[offset+5].bytes==std::vector<uint8_t>({1,15}),"management queue station/TID");
    check(e[offset+6].kind=="data-queue" && e[offset+6].bytes==std::vector<uint8_t>({1,0}),"data queue station/TID");
    check(isCommand(e[offset+7],SessionProtection),"protection requested only after queues");
    std::vector<uint8_t> protection(24);put32(protection.data()+4,1);put32(protection.data()+12,878);
    check(e[offset+7].bytes==protection,"complete session protection payload");
    check(m.phy && m.station && m.sessionRequested && m.authenticationPending,"authentication waits for real protection notification");
}
// SAE can outlast the first 900 ms window: like Linux mgd_prepare_tx, a later
// frame re-arms protection; the association re-arm never waits for Started.
static void sessionRearm() {
    Fixture f;auto &m=f.m;
    std::vector<uint8_t> protection(24);put32(protection.data()+4,1);put32(protection.data()+12,878);
    const auto before=m.trace.events.size();
    check(m.protectSession(false)==Error::None,"non-waiting re-arm succeeds");
    check(m.trace.events.size()==before+1 && isCommand(m.trace.events.back(),SessionProtection) &&
          m.trace.events.back().bytes==protection,"re-arm sends the complete protection payload");
    m.sessionEndNs=1;
    check(m.sessionRequested && !m.authenticationPending && !m.sessionTicks,"association re-arm owns the window without waiting");
    check(m.protectSession(false)==Error::None && !m.sessionEndNs,"a new window clears the previous end time until Started");
    m.sessionRequested=false;
    check(m.protectSession()==Error::None && m.sessionRequested && m.authenticationPending && m.sessionTicks==10,
          "authentication re-arm waits for Started");
}
// The external-auth budget bounds missing firmware TX reports only. A peer that
// never answers (wrong SAE password, AP gone) is the SME's timeout, not a fault.
static void authBudget() {
    for(bool unreported:{false,true}) {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"auth budget owner binds");
        m.externalAuth.chosen=true;m.externalAssociation.pendingTx=unreported;m.externalAuthTicks=1;
        uint64_t before=0;const bool hadFault=lastProperty(m.owner,"LastRuntimeFault",before);
        ItlMld::watchdogAction(&m,nullptr);
        uint64_t after=0;const bool fault=lastProperty(m.owner,"LastRuntimeFault",after) && (!hadFault || after!=before);
        if(unreported)check(fault && after==static_cast<uint64_t>(Error::Timeout),"an unreported frame at budget expiry is a firmware timeout");
        else check(!fault && m.externalAuth.selected() && !m.externalAuthTicks,"a silent peer leaves the runtime and selection to the SME");
    }
}
static void normalPhases() {
    for(bool fiveGhz:{false,true}) {
        Fixture f(fiveGhz);auto &m=f.m;
        check(m.configureRuntime()==Error::None,"runtime configuration succeeds");
        check(m.trace.events.size()==13 && !m.owner.wtasReads,"firmware without TAS skips WTAS and sends the bounded command sequence");
        check(isDebugToken(m.trace.events[0]),"Linux disable-debug-asserts token is the first runtime command");
        uint64_t disabled=0;check(lastProperty(m.owner,"DebugAssertsDisabled",disabled) && disabled==1,"acknowledged token recorded");
        check(isCommand(m.trace.events[1],{0,0x98}),"TX antenna configuration follows the token");
        check(isCommand(m.trace.events[5],CtdpConfiguration) && u32(m.trace.events[5].bytes.data()+4)==3450,"default RF budget precedes scan setup");
        check(isCommand(m.trace.events[9],MacConfiguration),"MAC ADD precedes LINK ADD");
        check(m.trace.events[9].bytes==linuxMac(1,false),"complete Linux MLD station MAC ADD payload");
        checkLink(m.trace.events[10],0);check(!m.phy && !m.station,"ADD leaves PHY/station uncreated");
        check(isCommand(m.trace.events[11],MacPowerTable) && m.trace.events[11].bytes==linuxMacPower(),
              "complete Linux MAC_PM_POWER_TABLE v3 payload follows LINK ADD");
        checkLink(m.trace.events[12],4);
        const auto startup=m.trace.events;
        m.trace.events.clear();check(m.authenticate()==Error::None,"authentication succeeds");checkAuthentication(m,0,fiveGhz);
        auto sequence=startup;sequence.insert(sequence.end(),m.trace.events.begin(),m.trace.events.end());
        check(powerBeforeActivation(sequence),"MAC power table precedes the first link activation");
        m.trace.events.clear();check(m.associate()==Error::None,"associated update succeeds");
        // mac80211.c:1830-1842 AUTH -> ASSOC: station, then TLC, then the vif
        // association (MAC, LINK); protection is released last.
        expectKinds(m.trace,{"command","command","command","command","command"});
        check(isCommand(m.trace.events[0],StationConfiguration) && u32(m.trace.events[0].bytes.data()+28)==0x123,"associated station AID");
        check(isCommand(m.trace.events[1],RateConfiguration),"associated TLC follows the station update");
        check(isCommand(m.trace.events[2],MacConfiguration) && m.trace.events[2].bytes==linuxMac(2,true,0x123),"associated MAC before link update");
        checkLink(m.trace.events[3],3,fiveGhz);
        check(isCommand(m.trace.events[4],SessionProtection) && u32(m.trace.events[4].bytes.data()+4)==3,"cancel protection after associated link update");
        check(!m.sessionRequested && !m.authenticationPending,"association clears protection ownership");
        // Linux iwl_mld_vif_cfg_changed (mld/mac80211.c), BSS_CHANGED_ASSOC:
        // with SYSTEM_STATISTICS_CMD v1 advertised, the statistics are
        // cleared and requested every 5 s right after the associated MAC.
        m.device.versions[22]=1;m.trace.events.clear();check(m.associate()==Error::None,"association with firmware statistics");
        // No session protection is left to cancel on this second association.
        expectKinds(m.trace,{"command","command","command","command","command","command"});
        const std::vector<uint8_t> clearStats={2,0,0,0,0,0,0,0,3,0,0,0},periodicStats={0,0,0,0,5,0,0,0,3,0,0,0};
        check(isCommand(m.trace.events[2],MacConfiguration) && isCommand(m.trace.events[3],TrafficLoad::Command) &&
              m.trace.events[3].bytes==clearStats && isCommand(m.trace.events[4],TrafficLoad::Command) &&
              m.trace.events[4].bytes==periodicStats && isCommand(m.trace.events[5],LinkConfiguration),
              "statistics clear and 5 s period follow the associated MAC, before the link update");
        m.trace.events.clear();m.requestStatistics(false);
        check(m.trace.events.size()==1 && isCommand(m.trace.events[0],TrafficLoad::Command) &&
              m.trace.events[0].bytes==std::vector<uint8_t>({1,0,0,0,0,0,0,0,0,0,0,0}),"leaving the BSS turns the notifications off");
        m.device.versions[22]=99;
    }
    Fixture f;check(f.m.link(wire::LinkPhase::Bind)==Error::NotReady && f.m.trace.events.empty(),"no bind without a PHY");
    check(f.m.link(wire::LinkPhase::Activate)==Error::NotReady && f.m.trace.events.empty(),"no activation without a PHY");
}
// Surface kit073/kit076 scenario: WPA2 AP on 2437 MHz (channel 6), 20 MHz,
// legacy rates. Firmware asserted on the first LINK_CONFIG after PHY ADD. The
// whole MAC ADD -> LINK ADD -> PHY ADD -> bind -> activate sequence is checked
// byte for byte against the Linux MLD model (mac80211.c:1131-1221).
static std::vector<uint8_t> channelSixLink(unsigned phase) {
    if(phase==0)return expectedLink(0);
    // Basic 1/2/5.5/11 -> CCK 0xf; no OFDM basic -> 6/12/24 mandatory
    // (link.c:140-166). Linux sends long preamble/slot before association
    // regardless of the AP capability (0x421) and the scanned beacon interval.
    if(phase==4)return expectedLink(4);
    return linuxLinkModify({phase==1?2u:1u,0,phase==2?1u:0u,0xf,0x15,0,0,100,0});
}
static void channelSixLegacy() {
    Fixture f;auto &m=f.m;f.channel.number=6;f.channel.ic_freq=2437;f.node.ni_capinfo=0x421;
    const uint8_t rates[]={0x82,0x84,0x8b,0x96,12,18,24,36};
    f.node.ni_rates.rs_nrates=sizeof(rates);std::memcpy(f.node.ni_rates.rs_rates,rates,sizeof(rates));
    check(m.configureRuntime()==Error::None && m.authenticate()==Error::None,"channel 6 legacy runtime and authentication");
    std::vector<const Event *> contexts;
    for(const auto &e:m.trace.events)if(isCommand(e,MacConfiguration) || isCommand(e,LinkConfiguration) || isCommand(e,PhyContext) ||
        isCommand(e,StationConfiguration))contexts.push_back(&e);
    check(contexts.size()==7,"MAC, LINK ADD, open ERP, PHY, bind, activate, station");
    check(isCommand(*contexts[2],LinkConfiguration) && contexts[2]->bytes==channelSixLink(4),"ch6: interface-open ERP MODIFY bytes");
    contexts.erase(contexts.begin()+2);
    check(isCommand(m.trace.events[11],MacPowerTable),"ch6: MAC power directly follows LINK ADD");
    check(isDebugToken(m.trace.events[0]),"ch6: debug-assert token first");
    // Negative controls for the token: wrong conf, wrong group (legacy 0 is
    // valid only through wireCommand normalization, never as a recorded id),
    // and a startup without the token are not the Linux first command.
    auto wrongConf=m.trace.events[0];put32(wrongConf.bytes.data()+4,0x00010000);
    auto wrongType=m.trace.events[0];put32(wrongType.bytes.data(),0x2a);
    auto wrongGroup=m.trace.events[0];wrongGroup.id.group=3;
    check(!isDebugToken(wrongConf) && !isDebugToken(wrongType) && !isDebugToken(wrongGroup) && !isDebugToken(m.trace.events[1]),
          "token payload/group mutations and the kit077 first command (TX_ANT) are rejected");
    check(isCommand(*contexts[0],MacConfiguration) && contexts[0]->bytes==linuxMac(1,false),"ch6: Linux MAC ADD bytes");
    check(isCommand(*contexts[1],LinkConfiguration) && contexts[1]->bytes==channelSixLink(0),"ch6: identity-only LINK ADD bytes");
    check(isCommand(*contexts[2],PhyContext) && contexts[2]->bytes==linuxPhy(1,6),"ch6: Linux PHY_CONTEXT ADD bytes");
    check(contexts[2]->bytes[12]==1 && !contexts[2]->bytes[13] && !contexts[2]->bytes[14] && contexts[2]->bytes[28]==4,
          "ch6: 2.4 GHz, MODE20, ctrl_pos 0, secondary on the other side (4)");
    check(isCommand(*contexts[3],LinkConfiguration) && contexts[3]->bytes==channelSixLink(1),"ch6: inactive RATES_INFO bind bytes");
    check(isCommand(*contexts[4],LinkConfiguration) && contexts[4]->bytes==channelSixLink(2),"ch6: ACTIVE activation with full snapshot bytes");
    // Negative controls: the kit078 mask-only payloads (no ac/fifos, no rates in
    // ACTIVE, no beacon interval, capability preamble/slot in bind) are rejected.
    auto kit078Bind=channelSixLink(1);std::memset(kit078Bind.data()+60,0,40);put32(kit078Bind.data()+136,0);
    put32(kit078Bind.data()+44,1);put32(kit078Bind.data()+48,1);
    std::vector<uint8_t> kit078Active(208);put32(kit078Active.data(),2);std::memcpy(kit078Active.data()+16,channelSixLink(1).data()+16,6);
    put32(kit078Active.data()+24,1);put32(kit078Active.data()+28,1);
    check(contexts[3]->bytes!=kit078Bind && contexts[4]->bytes!=kit078Active,"kit078 mask-only bind/activate payloads rejected");
    for(unsigned offset:{65u,73u,81u,89u}) {
        auto noFifo=channelSixLink(2);noFifo[offset]=0;
        check(contexts[4]->bytes!=noFifo,"every AC must carry its BZ EDCA FIFO bit");
    }
    check(isCommand(*contexts[5],StationConfiguration),"ch6: AP station only after activation");
    // Negative controls: the payloads kit073/kit076 sent must fail these checks.
    auto oldPhy=linuxPhy(1,6);oldPhy[28]=1;            // channel.secondary=1
    auto oldMac=linuxMac(1,false);put32(oldMac.data()+20,2|4|8|16); // mvm MAC_FILTER_* bits
    check(contexts[2]->bytes!=oldPhy && contexts[0]->bytes!=oldMac,"pre-fix PHY/MAC payloads are rejected by the Linux model");
    check(powerBeforeActivation(m.trace.events),"ch6: MAC power table sent between LINK ADD and activation");
    // Negative controls: the kit077 sequence (no MAC power table), a power
    // table after activation, or the BPS/wrong-keep-alive payloads must fail.
    auto withoutPower=m.trace.events;
    withoutPower.erase(std::remove_if(withoutPower.begin(),withoutPower.end(),[](const Event &e){return isCommand(e,MacPowerTable);}),withoutPower.end());
    check(withoutPower.size()+1==m.trace.events.size() && !powerBeforeActivation(withoutPower),"kit077 sequence without MAC power is rejected");
    auto late=withoutPower;
    for(size_t i=0;i<late.size();++i)if(isCommand(late[i],StationConfiguration)){late.insert(late.begin()+i,{"command",MacPowerTable,linuxMacPower(),late[i].epoch});break;}
    check(!powerBeforeActivation(late),"MAC power after activation is rejected");
    for(auto mutate:{0,1}) {
        auto wrong=m.trace.events;
        for(auto &e:wrong)if(isCommand(e,MacPowerTable)){if(mutate)put16(e.bytes.data()+6,0);else put16(e.bytes.data()+4,1);}
        check(!powerBeforeActivation(wrong),"BPS flag or zero keep-alive MAC power payload is rejected");
    }
}
static void authenticationFailures() {
    for(size_t failure=1;failure<=8;++failure) {
        Fixture f;f.m.trace.failAt=failure;
        check(f.m.authenticate()==Error::Firmware,"authentication propagates exact boundary failure");
        check(f.m.trace.events.size()==failure,"authentication stops at first failed command/queue");
        check(f.m.phy==(failure!=1),"PHY state published only after PHY command succeeds");
        check(f.m.station==(failure==8),"station state published only after both queues succeed");
        check(!f.m.sessionRequested && !f.m.authenticationPending,"failure never fabricates protection start");
    }
    Fixture f;f.node.ni_chan=nullptr;
    check(f.m.authenticate()==Error::Invalid && f.m.trace.events.empty(),"invalid channel has no firmware effects");
}
static void associationFailures() {
    for(size_t failure=1;failure<=5;++failure) {
        Fixture f;auto &m=f.m;m.phy=m.station=m.sessionRequested=true;m.trace.failAt=failure;
        check(m.associate()==Error::Firmware,"association propagates boundary failure");
        check(m.trace.events.size()==failure,"association failure never advances to later update/cancel");
        check(m.sessionRequested,"failed association/cancellation retains session ownership for stop");
    }
}
static void restartSequence() {
    Fixture f;auto &m=f.m;
    check(m.authenticate()==Error::None,"first epoch authentication");
    m.trace.events.clear();
    check(m.authenticate()==Error::None,"existing station restarts before new authentication");
    const auto baseline=m.trace.events;
    check(baseline.size()==28,"restart plus full fresh authentication sequence");
    for(size_t i=0;i<6;++i)check(baseline[i].kind==std::vector<std::string>{"stop","release-management","release-data","keys-reset","thermal","start"}[i],"stop/release/key reset precede firmware start");
    check(baseline[6].kind=="initialize-phy","fresh firmware calibrated before runtime ADD");
    check(isDebugToken(baseline[7]),"restart sends the debug-assert token first after calibration");
    checkLink(baseline[17],0);check(isCommand(baseline[18],MacPowerTable) && baseline[18].bytes==linuxMacPower(),"restart resends MAC power after LINK ADD");
    checkLink(baseline[19],4);checkAuthentication(m,20);check(powerBeforeActivation(baseline),"fresh epoch has MAC power before activation");
    for(size_t i=6;i<baseline.size();++i)check(baseline[i].epoch==2,"all recreated contexts belong to fresh firmware epoch");
    check(baseline[1].bytes[0]==1 && baseline[2].bytes[0]==1,"queues released only with confirmed stop evidence");
    // Each fallible boundary in the real restart/authentication flow, including
    // runtime MAC/LINK ADD and the inactive bind/activation of the fresh epoch.
    for(size_t failure=1;failure<=baseline.size();++failure) {
        if(baseline[failure-1].kind=="release-management" || baseline[failure-1].kind=="release-data" ||
           baseline[failure-1].kind=="keys-reset" || baseline[failure-1].kind=="thermal")continue;
        Fixture broken;auto &b=broken.m;b.station=b.phy=b.sessionRequested=b.authenticationPending=true;b.scanning=true;
        b.trace.failAt=failure;
        const auto result=b.authenticate();
        if(isDebugToken(baseline[failure-1])) {
            // Linux ignores the token's result: activation continues, the
            // outcome is only recorded.
            uint64_t disabled=1;
            check(result==Error::None && b.trace.events.size()==baseline.size() && lastProperty(b.owner,"DebugAssertsDisabled",disabled) && !disabled,
                  "failed debug-assert token is recorded and never aborts restart/authentication");
            continue;
        }
        check(result==(failure==1 || failure==6?Error::NotReady:Error::Firmware),"restart/authentication error propagated");
        if(failure==1) {
            expectKinds(b.trace,{"stop","release-management","release-data","thermal"});
            check(!b.trace.events[1].bytes[0] && !b.trace.events[2].bytes[0],"failed stop quarantines queues and never restarts");
        } else check(b.trace.events.size()==failure,"fresh epoch failure short-circuits remaining orchestration");
    }
    Fixture held;held.m.station=held.m.phy=true;held.m.thermalHoldoff.held=true;
    check(held.m.authenticate()==Error::Busy && held.m.trace.events.size()==5,"thermal holdoff cannot reload firmware");
    Fixture hot;hot.m.station=hot.m.phy=true;hot.m.device.thermal=true;
    check(hot.m.authenticate()==Error::Thermal && hot.m.pendingFault==Error::Thermal,"critical stop event fails before reload");
    for(const auto &event:hot.m.trace.events)check(event.kind!="start","critical stop event never starts firmware");
}
static void biosRuntimePolicy() {
    auto seed=[](ItlMld &m) {
        m.biosPower.maximumMw=2500;
        m.antennaVendorApproved = true;
        m.device.antenna.tas = true;
        m.owner.wtas.source = BiosSource::Acpi;
        m.owner.wtas.selection = 0x10001;
        m.biosSar.wrdsSource=BiosSource::Acpi;m.biosSar.profiles[0].enabled=true;
        for(auto &chain:m.biosSar.profiles[0].chains)for(auto &limit:chain)limit=42;
        m.biosSar.geographic.source=BiosSource::Acpi;m.biosSar.geographic.revision=3;m.biosSar.geographic.count=3;
        m.biosSar.geographic.bands[0][0]={20,1,2};
        uint8_t table[339] = {1, 0x34};
        m.biosSar.sgomEnabled = m.biosSar.parseSgom({table, sizeof(table)});
    };
    Fixture f;seed(f.m);check(f.m.configureRuntime()==Error::None,"configured BIOS policy accepted");
    const auto baseline=f.m.trace.events;check(baseline.size()==18,"PPAG, enabled SAR, geographic SAR, SGOM and WTAS precede MCC");
    check(isDebugToken(baseline[0]),"debug-assert token precedes BIOS power policy");
    check(isCommand(baseline[5],CtdpConfiguration) && baseline[5].bytes.size()==12 &&
          u32(baseline[5].bytes.data())==1 && u32(baseline[5].bytes.data()+4)==2500,"cTDP sends selected BIOS budget before scan setup");
    check(isCommand(baseline[8],PlatformAntennaGain) && baseline[8].bytes==std::vector<uint8_t>(32),
          "approved platform with no PPAG table sends the explicit firmware default");
    check(isCommand(baseline[9],ReduceTxPower) && baseline[9].bytes.size()==116 &&
          u16(baseline[9].bytes.data()+10)==42,"SAR v11 precedes MCC and MAC/link creation");
    check(isCommand(baseline[10],GeographicSar) && baseline[10].bytes.size()==136 &&
          u16(baseline[10].bytes.data()+4)==20,"geographic SAR follows acknowledged base SAR");
    std::vector<uint8_t> mapping(340);
    mapping[0] = 0x30;
    check(isCommand(baseline[11],{0x0c,0x04}) && baseline[11].bytes==mapping,"SGOM follows acknowledged geographic SAR with the filtered map");
    check(isCommand(baseline[12],TasConfiguration) && baseline[12].bytes.size()==44 &&
          u32(baseline[12].bytes.data()+40)==0x10001,"WTAS v5 follows SGOM");
    check(isCommand(baseline[13],MccUpdate) && isCommand(baseline[14],MacConfiguration),"regulatory query and contexts follow power policy");
    // The Surface has disabled WRDS and a loaded WGDS. SGOM applies there
    // even though firmware receives neither of the profile-limit commands.
    Fixture disabled; seed(disabled.m);
    disabled.m.biosSar.profiles[0].enabled = false;
    check(disabled.m.configureRuntime()==Error::None, "disabled WRDS permits runtime configuration");
    const auto &withoutBase = disabled.m.trace.events;
    check(withoutBase.size()==16 && isCommand(withoutBase[8],PlatformAntennaGain) &&
          isCommand(withoutBase[9],SarOffsetMapping) && withoutBase[9].bytes==mapping &&
          isCommand(withoutBase[10],TasConfiguration), "SGOM runs between PPAG and TAS with disabled WRDS");
    // Drive configureRuntime with an ACK in the second second or a still
    // device-owned slot at expiry. Only a completed command frees the slot.
    for(auto id:{PlatformAntennaGain,SarOffsetMapping,TasConfiguration}) {
        for(auto delay:{1500U,2001U}) {
            Fixture delayed;seed(delayed.m);
            delayed.m.device.delayedCommand=id;
            delayed.m.device.ackDelayMs=delay;
            const auto result=delayed.m.configureRuntime();
            if(delay==1500) {
                check(result==Error::None && delayed.m.trace.events.size()==baseline.size(),
                      "second-second antenna policy ACK permits MCC and link creation");
            } else {
                check(result==Error::Timeout && isCommand(delayed.m.trace.events.back(),id),
                      "missing antenna policy ACK quarantines the transport before the next submission");
            }
        }
    }
    for(size_t failure=1;failure<=baseline.size();++failure) {
        Fixture broken;seed(broken.m);broken.m.trace.failAt=failure;
        if(failure==1 || isCommand(baseline[failure-1],TasConfiguration)) {
            check(broken.m.configureRuntime()==Error::None && broken.m.trace.events.size()==baseline.size(),
                  "firmware refusal of the debug token or optional TAS allows configuration to continue");
            if (failure == 1) {
                uint64_t disabled = 1;
                check(lastProperty(broken.m.owner,"DebugAssertsDisabled",disabled) && !disabled,
                      "refused debug token is recorded");
            }
            continue;
        }
        check(broken.m.configureRuntime()==Error::Firmware,"runtime propagates BIOS/firmware failure");
        check(broken.m.trace.events.size()==failure,"failed policy never advances to later configuration or contexts");
    }
    // A firmware load or PHY fault before replay must supersede earlier success.
    for (const bool booted : {false, true}) {
        Fixture failed; seed(failed.m);
        check(failed.m.configureRuntime() == Error::None, "previous firmware accepted BIOS policy");
        const auto old = lastStringProperty(failed.m.owner, "BiosPolicyCommands");
        const auto previousGeneration = failed.m.device.generation();
        if (booted) failed.m.phyScript = {Error::Firmware};
        else failed.m.device.startScript = {{false, Error::Firmware}};
        check(failed.m.restartRuntime() == (booted ? Error::Firmware : Error::NotReady),
              "restart propagates failed firmware load or PHY setup");
        const auto current = lastStringProperty(failed.m.owner, "BiosPolicyCommands");
        check(!old.empty() && old != current, "failed restart replaces the previous policy history");
        if (booted) {
            check(failed.m.device.generation() > previousGeneration &&
                  current == BiosPolicyCommands(failed.m.device.generation()).text,
                  "new firmware generation has no completed policy commands after PHY failure");
        } else {
            check(current == "firmware-start-failed", "rejected boot leaves its own failure visible");
        }
    }
    // Restarts reapply the exact selected limits before fresh link creation.
    f.m.trace.events.clear();f.m.station=f.m.phy=true;
    f.m.owner.wtas.selection = 0;
    check(f.m.authenticate()==Error::None,"restart with selected BIOS policy");
    const auto &events=f.m.trace.events;
    check(isDebugToken(events[7]),"restart sends the token before BIOS policy");
    check(isCommand(events[12],CtdpConfiguration) && events[12].bytes==baseline[5].bytes,"restart reapplies identical cTDP budget");
    check(events[15].bytes==baseline[8].bytes && events[16].bytes==baseline[9].bytes && events[17].bytes==baseline[10].bytes,
          "restart reapplies PPAG and both SAR tables");
    check(isCommand(events[18],SarOffsetMapping) && events[18].bytes==mapping,"restart reapplies SGOM before WTAS");
    check(f.m.owner.wtasReads==2 && isCommand(events[19],TasConfiguration) &&
          u32(events[19].bytes.data()+40)==0,"restart re-reads WTAS and sends the disabled configuration");
    checkLink(events[22],0);checkLink(events[24],4);checkAuthentication(f.m,25);
}
// Literal MCC v10/v8 prefix: status ILLEGAL (4) still returns a usable US
// profile, cap=0x12345678, elapsed=0x1234, geo=1, source=cellular device.
static const uint8_t illegalProfile[]={4,0,0,0,0x53,0x55,0,0,0x78,0x56,0x34,0x12,
    0x34,0x12,1,0,4,0,0,0,2,0,0,0,9,0,0,0,0x19,0,0,0};
static const uint8_t usChub[]={0x53,0x55,4,0},caChub[]={0x41,0x43,3,0},wifiChub[]={0x53,0x55,5,0};
static void profile(ItlMld &m,uint32_t status,std::initializer_list<uint32_t> channels) {
    m.device.profile.assign(illegalProfile,illegalProfile+24);
    put32(m.device.profile.data(),status);put32(m.device.profile.data()+20,static_cast<uint32_t>(channels.size()));
    for(auto flags:channels){const auto n=m.device.profile.size();m.device.profile.resize(n+4);put32(m.device.profile.data()+n,flags);}
}
static void connected(Fixture &f) {
    auto &m=f.m;check(m.queryMcc(0x5a5a,16)==Error::None,"connected fixture has validated initial policy");
    m.radio.ic_bss->ni_chan=&m.radio.ic_channels[1];m.radio.ic_state=IEEE80211_S_RUN;m.station=true;
#ifdef BIGSURF_LINK_OWNERS
    m.resources.selectLegacy(m.legacyLink,f.node.ni_bssid);m.resources.stationConfigured(m.legacyLink);
#endif
    check(m.supplicantChannel.bind(&m),"connected fixture owns supplicant lease");
    m.externalAuth.chosen=true;m.externalAuth.value.frequency=2412;
    std::memcpy(m.externalAuth.value.bssid,f.node.ni_bssid,6);
    m.externalAssociation.connected=true;m.keys.materialPresent=true;
    m.externalSecurity.associate(m.externalAuth.value.bssid,true);
    const uint8_t material[16]={1};
    auto accepted=[](void *,const wire::SecurityKey &){return Error::None;};
    check(m.keys.install(0,false,material,16,0,0,nullptr,accepted)==Error::None &&
          m.keys.install(1,true,material,16,0,0,nullptr,accepted)==Error::None &&
          m.externalSecurity.port(1,m.keys)==Error::None,"connected fixture seeds production key/security owners");
    m.radio.ic_bss->ni_port_valid=1;m.trace.events.clear();
}
static void mccStartupAndRefresh() {
    Fixture f;auto &m=f.m;m.nvm.count=2;m.nvm.channels[1]=9;
    m.device.profile.assign(illegalProfile,illegalProfile+sizeof(illegalProfile));
    check(m.configureRuntime()==Error::None,"startup accepts ILLEGAL status 4 fallback profile");
    check(isCommand(m.trace.events[8],MccUpdate) && m.trace.events[8].bytes==
          std::vector<uint8_t>({'Z','Z',16,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}),
          "startup sends exact 28-byte ZZ/GetCurrent request");
    check(m.radio.ic_channels[1].ic_flags && !(m.radio.ic_channels[1].ic_flags&IEEE80211_CHAN_PASSIVE) &&
          (m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE),"production apply intersects active and radar/passive restrictions");
    bool country=false,status=false,cap=false,source=false;
    for(auto &p:m.owner.properties){country|=p.first=="MccCountry" && p.second==0x5553;status|=p.first=="MccStatus" && p.second==4;
        cap|=p.first=="MccCapabilities" && p.second==0x12345678;source|=p.first=="MccSource" && p.second==4;}
    check(country && status && cap && source,"registry metadata describes returned profile, not requested country");
    profile(m,5,{1});check(m.queryMcc(0x4341,3)==Error::None,"known low-priority map applied");
    check((m.radio.ic_channels[1].ic_flags&IEEE80211_CHAN_PASSIVE) && !m.radio.ic_channels[2].ic_flags,
          "short map disables omitted immutable NVM channels");
    profile(m,1,{9,9});check(m.queryMcc(0x4341,3)==Error::None && m.radio.ic_channels[2].ic_flags &&
        !(m.radio.ic_channels[1].ic_flags&IEEE80211_CHAN_PASSIVE) && !(m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE),
        "later map restores disabled channels and clears stale passive flags from immutable NVM");
    m.nvm.channels[1]=25;profile(m,0,{9,9});check(m.queryMcc(0x4341,3)==Error::None &&
        (m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE),"immutable NVM passive restriction survives permissive MCC");
    const auto flags=m.radio.ic_channels[1].ic_flags;
    for(unsigned mode=0;mode<5;++mode) {
        Fixture bad;profile(bad.m,0,{9});
        if(mode==0)bad.m.device.profile.resize(23);
        if(mode==1)put32(bad.m.device.profile.data()+20,116);
        if(mode==2)bad.m.device.profile.push_back(0);
        if(mode==3)put32(bad.m.device.profile.data(),9);
        if(mode==4)bad.m.device.versions[11]=4;
        check(bad.m.configureRuntime()==(mode==4?Error::Unsupported:Error::Firmware),"malformed/unknown-version startup fails closed");
        check(!bad.m.mccWork.valid && bad.m.policyBlocked(),"invalid startup never publishes policy");
        for(const auto &e:bad.m.trace.events)check(!isCommand(e,MacConfiguration) && !isCommand(e,LinkConfiguration),"invalid MCC prevents all MAC/link creation");
    }
    check(m.radio.ic_channels[1].ic_flags==flags,"unrelated failed candidates cannot mutate published channels");
}
static void deferredMcc() {
    Fixture startup;auto &s=startup.m;s.enabled=false;s.mccWork.reset(true);
    bool injected=false;
    s.device.inlineNotification=[&](CommandId id){if(id.opcode==0x98 && !injected){injected=true;s.queueMcc({usChub,4});}};
    check(s.configureRuntime()==Error::None && s.mccWork.pending && !s.policyBlocked(),
          "inline CHUB during startup retained behind initial query; the applied startup map does not gate");
    check(s.device.maxDepth==1 && s.trace.events.size()==13,"startup callback never recursively queries");
    s.enabled=true;s.device.inlineNotification={};s.trace.events.clear();ItlMld::watchdogAction(&s,nullptr);
    check(s.trace.events.size()==1 && isCommand(s.trace.events[0],MccUpdate) &&
        s.trace.events[0].bytes[0]==0x53 && s.trace.events[0].bytes[1]==0x55 && s.trace.events[0].bytes[2]==4,
        "watchdog consumes copied startup MCC/source, not caller storage or ZZ");
    check(!s.policyBlocked() && s.watchdogClock.delay==5000,"idle watchdog switches to 5 s cadence after deferred startup update");
    Fixture eligible;auto &m=eligible.m;connected(eligible);
    m.queueMcc({wifiChub,4});check(!m.policyBlocked() && m.trace.events.empty(),"associated WIFI source is ignored without invalidation");
    const auto eligibleGeneration=m.supplicantChannel.generation();
    m.queueMcc({usChub,4});m.queueMcc({caChub,4});
    check(!m.policyBlocked() && m.authorized() && m.trace.events.empty() && m.mccWork.pending && m.mccWork.latest.mcc==0x4341,
          "notifications coalesce without sends; the applied map keeps traffic authorized until the query (Linux)");
    injected=false;bool gatedDuringQuery=false;
    m.device.inlineNotification=[&](CommandId id){if(id.opcode==MccUpdate.opcode && !injected){injected=true;m.queueMcc({usChub,4});
        gatedDuringQuery=m.policyBlocked() && !m.authorized();
        check(m.queryMcc(0x4341,3)==Error::NotReady,"nested synchronous query is rejected");}};
    ItlMld::watchdogAction(&m,nullptr);
    check(gatedDuringQuery,"only the running query briefly gates traffic");
    check(m.trace.events.size()==1 && m.trace.events[0].bytes[0]==0x41 && m.trace.events[0].bytes[1]==0x43 &&
        m.trace.events[0].bytes[2]==3 && m.mccWork.pending && m.authorized() && m.watchdogClock.delay==0,
        "latest pre-query value consumed in place; newer inline update retained and rescheduled immediately");
    m.device.inlineNotification={};ItlMld::watchdogAction(&m,nullptr);
    check(m.trace.events.size()==2 && m.trace.events[1].bytes[0]==0x53 && m.device.maxDepth==1 &&
        m.authorized() && m.keys.materialPresent && m.enabled && m.txClock.delay==0 && !m.mccWork.pending &&
        m.supplicantChannel.generation()==eligibleGeneration && !m.supplicantChannel.queued(),
        "compatible associated connection keeps its epoch across both in-place refreshes");
    for(const auto &e:m.trace.events)check(e.kind!="stop","in-place refresh never stops firmware");
    // A different country: repeating the applied US/4 is a no-op (duplicateChub).
    m.mccWork.stateDeferred=true;m.queueMcc({caChub,4});ItlMld::watchdogAction(&m,nullptr);
    check(m.stateClock.delay==0 && !m.mccWork.stateDeferred,"blocked state timer is explicitly rearmed, not silently stranded");
    Fixture normal;auto &n=normal.m;connected(normal);
    n.device.inlineNotification=[&](CommandId){n.queueMcc({caChub,4});}; // changed country
    const uint32_t zero=0;check(n.command(CtdpConfiguration,&zero,4)==Error::None,"normal command can receive inline CHUB");
    check(n.device.maxDepth==1 && n.trace.events.size()==1 && n.mccWork.pending && !n.policyBlocked(),
          "normal command notification never recurses and does not gate");
    n.device.inlineNotification={};const auto normalGeneration=n.supplicantChannel.generation();
    check(n.command(ScanRequest,&zero,4)==Error::None && n.trace.events.size()==2,"pending refresh never refuses firmware control work");
    n.serviceMcc();
    check(n.enabled && n.keys.materialPresent && n.authorized() && n.supplicantChannel.generation()==normalGeneration &&
          isCommand(n.trace.events.back(),MccUpdate) && n.trace.events.size()==3,"compatible refresh continues the exchange in place");
    // The synchronous query itself is the only gate: everything nested in it
    // is refused without commands and the deferred state action is rearmed.
    Fixture gated;auto &g=gated.m;g.queueMcc({usChub,4});
    bool nested=false;Error scanResult=Error::None,authResult=Error::None;int stateResult=0;size_t nestedEvents=0;
    g.device.inlineNotification=[&](CommandId id) {
        if(id.opcode!=MccUpdate.opcode || nested)return;
        nested=true;nestedEvents=g.trace.events.size();
        scanResult=g.scan();authResult=g.authenticate();stateResult=ItlMld::newState(&g.radio,IEEE80211_S_SCAN,-1);
        g.requested=IEEE80211_S_AUTH;ItlMld::stateAction(&g,nullptr);nestedEvents=g.trace.events.size()-nestedEvents;
    };
    g.serviceMcc();
    check(nested && scanResult==Error::Busy && authResult==Error::Busy && stateResult==EBUSY && !g.scanQueued && !nestedEvents,
          "exact production scan/auth/newState cannot pass the running-query gate");
    check(g.stateClock.delay==0 && !g.mccWork.stateDeferred && g.enabled,"query completion explicitly rearms the deferred state action");
    Fixture during;auto &d=during.m;connected(during);d.queueMcc({usChub,4});
    d.device.inlineNotification=[&](CommandId){++d.trace.epoch;};d.serviceMcc();
    check(d.pendingFault==Error::NotReady && !d.mccWork.querying && !d.enabled && !d.authorized(),
        "epoch replacement during query rejects response and cannot strand querying/watchdog state");
    Fixture reset;auto &r=reset.m;connected(reset);r.queueMcc({usChub,4});
    BSSupplicantPort port={};check(r.portSupplicant(port)==Error::None && !r.externalSecurity.open,
        "pending refresh never blocks explicit port closure");
    port.authorized=1;check(r.portSupplicant(port)==Error::None && r.authorized(),
        "pending refresh does not refuse port reopening on the applied map");
    // An invalid CHUB still closes everything at once: no frame on unverified policy.
    const uint8_t lowercase[]={'u','s',2,0};r.queueMcc({lowercase,4});r.data.inFlight=r.management.inFlight=1;
    check(r.policyBlocked() && !r.authorized(),"invalid CHUB gates traffic immediately");
    port.authorized=0;check(r.portSupplicant(port)==Error::None && !r.externalSecurity.open,
        "invalid policy never blocks explicit port closure or waits on stale traffic");
    port.authorized=1;check(r.portSupplicant(port)==Error::NotReady && !r.authorized(),"invalid policy blocks port reopening");
    BSSupplicantDeauthenticate request={};request.reason=3;std::memcpy(request.peer,r.externalAuth.value.bssid,6);
    check(r.deauthenticateSupplicant(request)==Error::None && !r.enabled && !r.keys.materialPresent,
        "explicit reset under invalid policy stops without a deauthentication frame");
    for(const auto &event:r.trace.events)check(event.kind!="command" && event.kind!="management-queue",
        "management and deauth cannot transmit on unverified policy");
    Fixture stale;auto &e=stale.m;connected(stale);e.queueMcc({usChub,4});++e.trace.epoch;e.serviceMcc();
    check(!e.enabled && !e.mccWork.accepting,"stale tagged work shuts down without querying replacement firmware");
    for(const auto &event:e.trace.events)check(!isCommand(event,MccUpdate),"stale mailbox cannot submit any query");
    const auto old=e.trace.events.size();e.queueMcc({usChub,4});e.serviceMcc();
    check(e.trace.events.size()==old && !e.mccWork.pending,"teardown rejects late notification and clears pending work");
}
static void regulatoryLoss() {
    Fixture f;auto &m=f.m;connected(f);profile(m,0,{0});
    m.radio.ic_if.if_snd.count=3;m.radio.ic_mgtq.count=2;m.radio.ic_pwrsaveq.count=1;
    const auto generation=m.supplicantChannel.generation();const auto freed=freedPackets;
    m.queueMcc({usChub,4});ItlMld::watchdogAction(&m,nullptr);
    check(!m.enabled && !m.station && !m.authorized() && !m.keys.materialPresent && !m.externalSecurity.open &&
        !m.radio.ic_bss->ni_port_valid,"forbidden current channel closes port, stops firmware and erases old keys");
    check(freedPackets==freed+6 && !m.radio.ic_if.if_snd.count && !m.radio.ic_mgtq.count &&
        !m.radio.ic_pwrsaveq.count,"old Ethernet/management/power-save packets discarded, not sent on invalid channel");
    check(m.trace.events.size()==5 && isCommand(m.trace.events[0],MccUpdate) && m.trace.events[1].kind=="stop" &&
        m.trace.events[2].kind=="release-management" && m.trace.events[3].kind=="release-data",
        "exact production loss path stops DMA before releasing queues, no management/deauth command");
    const auto *event=m.supplicantChannel.front();BSSupplicantDisconnected loss={};
    check(event && event->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS && event->length==sizeof(loss) &&
        event->frequency==2412 && event->generation==generation+1 && m.supplicantChannel.queued()==1 &&
        m.supplicantChannel.generation()==generation+1,"single typed regulatory loss replaces reset event after quiescence");
    std::memcpy(&loss,event->data,sizeof(loss));
    check(loss.source==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY && loss.reason==BS_SUPPLICANT_REGULATORY_REASON &&
        loss.previousGeneration==generation && !std::memcmp(loss.peer,f.node.ni_bssid,6) && m.pendingFault==Error::None,
        "genuine local regulatory loss preserves peer/epoch, invents neither AP event nor firmware fault");
    check(m.watchdogClock.cancelled && m.txClock.cancelled && m.stateClock.cancelled,"stopped epoch has no stranded active timers");
    Fixture unwind;auto &u=unwind.m;connected(unwind);profile(u,0,{0});u.supplicantOperations=1;
    u.queueMcc({usChub,4});u.serviceMcc();
    check(u.trace.events.empty() && u.mccWork.pending && u.enabled && u.authorized(),
          "a refresh is never queried inside an outer key/EAPOL operation");
    u.regulatoryDisconnect();
    check(u.lossPending && u.enabled && !u.authorized() && !u.externalSecurity.open && u.keys.materialPresent,
        "loss during outer operation closes traffic immediately but defers destructive helper reset");
    u.supplicantOperations=0;u.finishConnectionLoss();check(!u.enabled && !u.keys.materialPresent,"outer unwind finalizes confirmed stop and key erasure once");
    // The outer unwind only schedules the refresh; the watchdog then finds the
    // operating channel disabled and publishes exactly one typed loss.
    Fixture later;auto &l=later.m;connected(later);profile(l,0,{0});const auto laterGeneration=l.supplicantChannel.generation();
    l.supplicantOperations=1;l.queueMcc({usChub,4});l.watchdogClock.delay=999;l.supplicantOperations=0;l.finishSupplicantOperation();
    check(l.enabled && l.authorized() && l.watchdogClock.delay==0 && l.trace.events.empty(),"outer unwind schedules, never queries");
    ItlMld::watchdogAction(&l,nullptr);
    check(!l.enabled && l.supplicantChannel.queued()==1 && l.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS &&
          l.supplicantChannel.generation()==laterGeneration+1 && l.pendingFault==Error::None,"deferred refresh disabling the operating channel is one typed loss");
    // Discovery (scan in flight) is refreshed in place even when the new map
    // disables the scanned channel; no epoch, stop, event or fault.
    for(unsigned disabling=0;disabling<2;++disabling) {
        Fixture discovery;auto &scan=discovery.m;check(scan.supplicantChannel.bind(&scan),"discovery owns service lease");
        if(disabling)profile(scan,0,{0});
        const auto g=scan.supplicantChannel.generation();
        scan.scanning=true;scan.scanTicks=150;scan.queueMcc({usChub,4});ItlMld::watchdogAction(&scan,nullptr);
        check(scan.enabled && scan.scanning && scan.scanTicks==149 && !scan.supplicantChannel.queued() &&
              scan.supplicantChannel.generation()==g && scan.pendingFault==Error::None && !scan.lossPending,
              "country change during discovery keeps the scan, epoch and lease");
        check(scan.trace.events.size()==1 && isCommand(scan.trace.events[0],MccUpdate),"discovery refresh is one query, no stop");
        check(scanChannelEnabled(scan.radio.ic_channels,1)==!disabling,"scan results follow the applied map");
    }
    Fixture malformed;auto &bad=malformed.m;connected(malformed);bad.device.profile.assign(23,0);bad.queueMcc({usChub,4});bad.serviceMcc();
    check(bad.pendingFault==Error::Firmware && !bad.authorized() && !bad.mccWork.valid,"malformed refresh cannot retain stale permissive authorization");
    Fixture unsupported;auto &v=unsupported.m;connected(unsupported);v.device.versions[15]=3;v.queueMcc({usChub,4});v.serviceMcc();
    check(v.pendingFault==Error::Unsupported && !v.authorized(),"unsupported CHUB ABI invalidates traffic instead of silently retaining stale policy");
}
// Surface regression (kit075): firmware repeats the applied country after
// every start. A repeat must neither invalidate policy nor reset the epoch;
// a different country still defers and gates traffic.
static void duplicateChub() {
    Fixture f;auto &m=f.m;connected(f);
    ChubUpdate same;check(same.parse({usChub,4},1,false),"fixture CHUB parses");
    m.mccWork.applied=same;const auto g=m.supplicantChannel.generation();
    check(m.authorized() && !m.policyBlocked(),"connected fixture starts with applied policy");
    m.queueMcc({usChub,4});
    check(!m.mccWork.pending && !m.mccWork.invalid && !m.mccWork.interrupted && !m.policyBlocked() && m.authorized() &&
          m.mccDuplicateChubs==1 && m.supplicantChannel.generation()==g,"repeated applied country is ignored without reset");
    m.queueMcc({caChub,4});
    check(m.mccWork.pending && !m.policyBlocked() && m.authorized() && m.trace.events.empty(),
          "different country defers a query on the applied map without gating traffic");
    m.queueMcc({usChub,4});
    check(m.mccWork.pending && m.mccWork.latest.mcc==0x5553 && m.mccDuplicateChubs==1,"while pending, a matching CHUB is newest work, not a duplicate");
}
// Surface kit079: firmware sends CHUB CN/5 (WIFI source) during or after the
// startup GetCurrent query. Linux mld/mcc.c:279-309 re-queries and replaces the
// regdomain only for a changed profile (mcc.c:113-118); it never restarts
// firmware, and cfg80211 disconnects only an interface whose operating channel
// became disabled. Every case below must keep firmware, epoch and lease.
static const uint8_t cnWifiChub[]={'N','C',5,0},usBiosChub[]={'S','U',2,0};
static std::vector<uint8_t> mccReply(uint32_t status,uint16_t mcc,uint8_t source,std::initializer_list<uint32_t> channels) {
    std::vector<uint8_t> p(24);put32(p.data(),status);put16(p.data()+4,mcc);p[16]=source;
    put32(p.data()+20,static_cast<uint32_t>(channels.size()));
    for(auto flags:channels){const auto n=p.size();p.resize(n+4);put32(p.data()+n,flags);}
    return p;
}
static size_t countKind(const ItlMld &m,const char *kind) {
    return static_cast<size_t>(std::count_if(m.trace.events.begin(),m.trace.events.end(),[&](const Event &e){return e.kind==kind;}));
}
static size_t countQueries(const ItlMld &m) {
    return static_cast<size_t>(std::count_if(m.trace.events.begin(),m.trace.events.end(),[](const Event &e){return isCommand(e,MccUpdate);}));
}
static BSSupplicantScan scanRequest(const ItlMld &m) {
    BSSupplicantScan r={};r.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(r.lease),m.supplicantChannel.generation()};return r;
}
// Idle bound owner with stopped firmware and two NVM channels (1 and 2).
static void idleOwner(Fixture &f) {
    auto &m=f.m;m.nvm.count=2;m.nvm.channels[1]=9;m.stackNewState=[](Radio *,int,int){return 0;};
    check(m.supplicantChannel.bind(&m),"idle owner binds");m.enabled=false;m.mccWork.reset();
}
// #672 production queryMcc/scanSupplicant/scan(): a UHB NVM and MCC map open
// or close 6 GHz; a supplicant scan that includes 6 GHz is split as cfg80211
// splits it, the 6 GHz part following the first part's completion.
static std::vector<uint8_t> uhbReply(bool open) {
    auto p=mccReply(0,0x3030,7,{9,25});put32(p.data()+20,110);
    for(unsigned i=2;i<110;++i){const auto n=p.size();p.resize(n+4);put32(p.data()+n,i>=51 && open?9U:0U);}
    return p;
}
static void uhbOwner(Fixture &f,bool open,uint32_t sku) {
    auto &m=f.m;idleOwner(f);m.nvm.count=110;m.nvm.sku=sku;for(unsigned i=51;i<110;++i)m.nvm.channels[i]=9;
    m.device.profiles={uhbReply(open)};
}
static void sixGhzSplitScan() {
    for(const bool he:{true,false}) {
        Fixture f;auto &m=f.m;uhbOwner(f,true,he?ht::Sku11ax:0);
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None,"6 GHz: supplicant scan starts");
        check(m.sixBand.enabledCount()==(he?59U:0U) && m.sixBand.pscCount()==(he?15U:0U),"6 GHz: applied UHB map opens 59 channels, 15 PSC");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && isCommand(m.trace.events.back(),ScanRequest) && m.scanScratch.count==2 &&
              m.sixScan.pending==he && !m.sixScan.second,"6 GHz: the first part scans 2.4 GHz only");
        for(unsigned i=0;i<m.scanScratch.count;++i)check(m.scanScratch.channels[i].flags>>30==1,"6 GHz: first part has no 6 GHz channel");
        const auto commands=m.trace.events.size();const auto first=m.scanUid;m.scanning=false;
        const auto second=m.scan(true);
        if(!he){check(second==Error::Invalid && m.trace.events.size()==commands,"6 GHz: no HE on the band, no 6 GHz part");continue;}
        check(second==Error::None && m.scanning && m.sixScan.second && !m.sixScan.pending && m.trace.events.size()==commands+1 &&
              isCommand(m.trace.events.back(),ScanRequest) && m.scanScratch.count==15 && m.scanScratch.general.flags2==4 &&
              m.scanUid!=first && m.scanScratch.channelFlags==six::ChannelPscNoFilter,
              "6 GHz: the second part scans the 15 PSC channels under a new UID");
        for(unsigned i=0;i<m.scanScratch.count;++i)
            check(m.scanScratch.channels[i].flags==(2U<<30) && m.scanScratch.channels[i].number%16==5 && m.scanScratch.channels[i].psd==127,
                  "6 GHz: PSC channel on PHY band 6 with reserved PSD");
        m.scanning=false;check(m.scan(true)==Error::Invalid,"6 GHz: no third part");
    }
    // A request naming only 6 GHz channels starts with the 6 GHz part.
    {
        Fixture f;auto &m=f.m;uhbOwner(f,true,ht::Sku11ax);
        auto request=scanRequest(m);request.frequencyCount=2;request.frequencies[0]=5995;request.frequencies[1]=6135;
        check(m.scanSupplicant(&request)==Error::None,"6 GHz-only scan accepted on an open band");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && m.sixScan.second && m.scanScratch.count==1 && m.scanScratch.channels[0].number==37,
              "6 GHz-only scan: PSC 37 of the two listed channels");
    }
    // A known reporting BSS on non-PSC channel 9 is the sole destination.
    // Its BSSID selects a directed scan even with no colocated hints in this part.
    {
        Fixture f;auto &m=f.m;uhbOwner(f,true,ht::Sku11n|ht::Sku11ac|ht::Sku11ax);
        auto request=scanRequest(m);request.ssidCount=request.frequencyCount=1;request.frequencies[0]=5995;
        BSMlProbeTarget target={{2,1,2,3,4,5},10,{255,8,107,1,0,1,0,2,0x12,0}};
        check(m.scanSupplicant(&request,&target)==Error::None,"directed UHB scan accepted");
        ItlMld::stateAction(&m,nullptr);
        const auto &out=m.scanScratch;
        check(m.scanning && out.count==1 && out.channels[0].number==9 && !(out.channels[0].flags&six::ChannelForcePassive) &&
              out.bands[2].length==10 && out.probe[out.bands[2].offset]==1 && out.probe[out.bands[2].offset+1]==8 &&
              !std::memcmp(out.probe+16,target.bssid,6) && out.common.length==target.length &&
              !std::memcmp(out.probe+out.common.offset,target.ie,target.length),
              "6 GHz non-PSC uses the named BSSID and common MLE after its band elements");
        m.scanning=false;m.sixBand.channels[six::indexOf(9)].passive=true;
        check(m.scanSupplicant(&request,&target)==Error::Invalid,"no directed probe on a no-IR 6 GHz channel");
    }
    // Where the map closes 6 GHz no 6 GHz channel is scanned or accepted.
    {
        Fixture f;auto &m=f.m;uhbOwner(f,false,ht::Sku11ax);
        auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None && !m.sixBand.enabledCount(),"closed map: 6 GHz closed");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && !m.sixScan.pending && m.scanScratch.count==2,"closed map: one 2.4 GHz part only");
        m.scanning=false;request.frequencyCount=1;request.frequencies[0]=6135;
        check(m.scanSupplicant(&request)==Error::Invalid,"closed map: a 6 GHz frequency is refused");
    }
}
static void inPlaceRefresh() {
    // 1. CHUB CN/5 during the startup query that applies 00/7, then a scan.
    {
        Fixture f;auto &m=f.m;idleOwner(f);const auto g=m.supplicantChannel.generation();
        m.device.profiles={mccReply(0,0x3030,7,{9,25}),mccReply(0,0x434e,5,{9,9})};
        bool injected=false;
        m.device.inlineNotification=[&](CommandId id){if(id.opcode==MccUpdate.opcode && !injected){injected=true;m.queueMcc({cnWifiChub,4});}};
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None,"supplicant scan starts firmware despite a CHUB during the startup query");
        m.device.inlineNotification={};
        check(injected && m.enabled && m.mccWork.pending && !m.policyBlocked() && m.supplicantChannel.generation()==g &&
              !m.supplicantChannel.queued() && m.watchdogClock.delay==0 && m.scanQueued,
              "startup CHUB keeps the epoch, schedules the refresh and does not refuse the scan");
        check((m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE) && m.mccWork.applied.mcc==0x3030 && m.mccWork.applied.source==7,
              "startup applies the returned 00/DEFAULT map");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && isCommand(m.trace.events.back(),ScanRequest) && m.scanScratch.count==2,"scan submitted on the applied map");
        ItlMld::watchdogAction(&m,nullptr);
        check(m.scanning && m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() && !m.lossPending &&
              countKind(m,"stop")==0 && countKind(m,"start")==1 && countQueries(m)==2 && !m.mccWork.pending,
              "Surface startup CHUB: one in-place query, no firmware stop, no generation change, scan continues");
        check(u16(m.trace.events.back().bytes.data())==0x434e && m.trace.events.back().bytes[2]==5 &&
              m.mccWork.applied.mcc==0x434e && m.mccWork.applied.source==5 &&
              m.radio.ic_channels[2].ic_flags && !(m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE),
              "changed CN profile replaced the map in place");
        const auto events=m.trace.events.size();m.queueMcc({cnWifiChub,4});ItlMld::watchdogAction(&m,nullptr);
        check(!m.mccWork.pending && m.mccDuplicateChubs==1 && m.trace.events.size()==events,"repeated CN/5 is a duplicate: nothing sent");
    }
    // 2. The startup query already answers CN/5: the racing CHUB sends nothing.
    {
        Fixture f;auto &m=f.m;idleOwner(f);
        m.device.profiles={mccReply(0,0x434e,5,{9,9})};bool injected=false;
        m.device.inlineNotification=[&](CommandId id){if(id.opcode==MccUpdate.opcode && !injected){injected=true;m.queueMcc({cnWifiChub,4});}};
        const auto request=scanRequest(m);check(m.scanSupplicant(&request)==Error::None,"scan with racing CHUB");
        m.device.inlineNotification={};ItlMld::watchdogAction(&m,nullptr);
        check(injected && countQueries(m)==1 && m.mccDuplicateChubs==1 && !m.mccWork.pending && m.enabled && countKind(m,"stop")==0,
              "CHUB equal to the startup answer is consumed as a duplicate without a query");
    }
    // 3. CHUB during a supplicant scan, unchanged profile (SAME_CHAN_PROFILE).
    for(unsigned status:{1U,5U}) {
        Fixture f;auto &m=f.m;idleOwner(f);const auto g=m.supplicantChannel.generation();
        const auto request=scanRequest(m);check(m.scanSupplicant(&request)==Error::None,"scan for unchanged-profile refresh");
        ItlMld::stateAction(&m,nullptr);check(m.scanning,"scan in flight");
        // Negative control: the non-changed reply carries a map that would
        // disable everything; Linux ignores it, so must we.
        m.device.profiles={mccReply(status,0x434e,5,{0,0})};m.queueMcc({cnWifiChub,4});ItlMld::watchdogAction(&m,nullptr);
        check(m.scanning && m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() && countKind(m,"stop")==0 &&
              m.radio.ic_channels[1].ic_flags && m.radio.ic_channels[2].ic_flags==0 && scanChannelEnabled(m.radio.ic_channels,1),
              "unchanged/low-priority answer keeps the applied map and the scan");
        uint64_t replaced=1;check(lastProperty(m.owner,"MccLastQueryReplacedMap",replaced) && !replaced,"refresh records that the map was kept");
        check(m.mccWork.applied.mcc==0x434e && m.mccWork.applied.source==5,"responding country/source recorded as Linux records mcc_src");
    }
    // 4. Changed profile while idle (firmware running, no scan, no selection).
    {
        Fixture f;auto &m=f.m;idleOwner(f);
        const auto request=scanRequest(m);check(m.scanSupplicant(&request)==Error::None,"start firmware");
        ItlMld::stateAction(&m,nullptr);m.scanning=false; // the scan completed
        const auto g=m.supplicantChannel.generation();const auto before=m.trace.events.size();
        m.device.profiles={mccReply(0,0x5553,2,{9,25})};m.queueMcc({usBiosChub,4});ItlMld::watchdogAction(&m,nullptr);
        check((m.radio.ic_channels[2].ic_flags&IEEE80211_CHAN_PASSIVE) && m.enabled && m.supplicantChannel.generation()==g &&
              m.trace.events.size()==before+1 && countKind(m,"stop")==0,"idle passive change is applied in place");
        m.device.profiles={mccReply(4,0x4341,3,{9,0})};m.queueMcc({caChub,4});ItlMld::watchdogAction(&m,nullptr);
        check(!m.radio.ic_channels[2].ic_flags && !scanChannelEnabled(m.radio.ic_channels,2) && scanChannelEnabled(m.radio.ic_channels,1) &&
              m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() && countKind(m,"stop")==0,
              "idle ILLEGAL-status channel removal is applied in place without a stop");
        auto narrow=scanRequest(m);narrow.frequencyCount=1;narrow.frequencies[0]=2417;
        check(m.scanSupplicant(&narrow)==Error::Invalid && !m.scanQueued,"newly disabled channel can no longer be requested");
        check(m.scanSupplicant(&request)==Error::None,"scan on the new map");ItlMld::stateAction(&m,nullptr);
        check(m.scanning && m.scanScratch.count==1 && m.scanScratch.channels[0].number==1,"new scan transmits only on enabled channels");
    }
    // 5. Associated: only a disabled operating channel disconnects.
    {
        Fixture f;auto &m=f.m;m.nvm.count=2;m.nvm.channels[1]=9;connected(f);
        const auto g=m.supplicantChannel.generation();
        m.device.profiles={mccReply(0,0x5553,4,{9,9}),mccReply(0,0x5553,4,{9,0}),mccReply(0,0x5553,4,{25,0}),
                           mccReply(1,0x5553,4,{0,0}),mccReply(0,0x5553,4,{0,9})};
        m.queueMcc({cnWifiChub,4});
        check(!m.mccWork.pending && countQueries(m)==0,"WIFI-source CHUB while associated is ignored (mcc.c:289-293)");
        const char *labels[]={"enabling a non-operating channel keeps the link","disabling a non-operating channel keeps the link",
                              "a passive-only operating channel keeps the link","SAME_CHAN_PROFILE never applies its disabling map"};
        for(unsigned step=0;step<4;++step) {
            m.queueMcc({caChub,4});ItlMld::watchdogAction(&m,nullptr);
            check(m.enabled && m.authorized() && m.keys.materialPresent && m.supplicantChannel.generation()==g &&
                  !m.supplicantChannel.queued() && countKind(m,"stop")==0 && countQueries(m)==step+1,labels[step]);
        }
        check((m.radio.ic_channels[1].ic_flags&IEEE80211_CHAN_PASSIVE) && !m.radio.ic_channels[2].ic_flags,"passive-only map still applied");
        m.queueMcc({caChub,4});ItlMld::watchdogAction(&m,nullptr);
        const auto *event=m.supplicantChannel.front();
        check(!m.enabled && event && event->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS && m.supplicantChannel.queued()==1 &&
              m.supplicantChannel.generation()==g+1 && countKind(m,"stop")==1 && m.pendingFault==Error::None,
              "disabling the operating channel publishes exactly one typed regulatory loss");
    }
}
// Called by the real userspace backend test's substituted IOKit key operation.
// Everything from keySupplicant through fail/outer unwind/stop/event publication
// is exact production code, with real SupplicantSecurity and CcmpKeys helpers.
// Scenarios: 0 CHUB inline in SEC_KEY, 1 CHUB queued before the key, 4 CHUB
// pumped during an EAPOL wait (all compatible: the call succeeds in the same
// epoch and the post-return watchdog refreshes in place); 2 CHUB inline in
// SEC_KEY whose refresh disables the operating channel (call succeeds, then
// one typed REGULATORY_LOSS); 3 invalid CHUB inline plus failed DMA stop.
#ifdef BIGSURF_ML_RSN_BRIDGE
// The userspace SAE/RSN process fixture drives these exact driver members
// synchronously in place of IOConnectCallStructMethod and the radio.
static Fixture *rsnFixture;
extern "C" void BSMlRsnStart(const BSMlAssociationInfo *info) {
    delete rsnFixture;rsnFixture=new Fixture(true);
    auto &m=rsnFixture->m;const auto &link=info->links[info->ap.id];
    std::memcpy(rsnFixture->node.ni_bssid,link.bssid,6);
    std::memcpy(m.resources.local,info->localMld,6);std::memcpy(m.legacyLink.local,link.local,6);
    m.ml.select(info->ap,info->localMld);
    check(m.authenticate()==Error::None,"ML RSN active station configured");
    m.ml.info=*info;
    check(m.associate()==Error::None && m.supplicantChannel.bind(&m),"ML RSN associated station and service");
    while(m.supplicantChannel.generation()<info->query.lease.generation)m.supplicantChannel.advance();
    m.externalAssociation.connected=true;m.externalSecurity.associate(info->ap.address,true,&m.legacyLink.integrityKeys);
    m.externalSecurity.mlKeysReady(false);
    m.device.pumpNotification=[&m](){
        if(m.keyFence.pending() && !m.trace.events.empty() && isCommand(m.trace.events.back(),RxQueueSync)){
            uint8_t marker[12]={};put32(marker,8);put32(marker+8,u32(m.keyFence.command().data+16));
            check(m.keyFence.complete({marker,sizeof(marker)}),"firmware echoes RSN key mutation fence");
        }
        uint64_t cookie=0;if(m.externalEapol.pending())check(m.externalEapol.complete(1,cookie),"firmware completes RSN EAPOL TX");
    };
}
extern "C" int BSMlRsnKey(const BSMlKey *request){return int(rsnFixture->m.mlKeySupplicant(*request));}
extern "C" int BSMlRsnEapol(const BSSupplicantEapol *request){return int(rsnFixture->m.eapolSupplicant(*request));}
extern "C" int BSMlRsnPort(const BSSupplicantPort *port){
    if(!rsnFixture)return port->authorized?-1:0;
    auto &m=rsnFixture->m;
    return m.portSupplicant(*port)==Error::None && m.authorized()==bool(port->authorized)?0:-1;
}
extern "C" void BSMlRsnFinish(){delete rsnFixture;rsnFixture=nullptr;}
#endif
extern "C" int BSMccInterruptedKey(const BSSupplicantKey *request,BSSupplicantEvent *event,uint64_t *generation,unsigned scenario) {
    Fixture f;auto &m=f.m;std::memcpy(f.node.ni_bssid,request->peer,6);connected(f);
    while(m.supplicantChannel.generation()<7)m.supplicantChannel.advance();
    m.externalAuth.value.frequency=5180;
    if(scenario==2)profile(m,0,{0}); // the refreshed map disables the operating channel
    const uint8_t invalidChub[]={'u','s',2,0};
    if(scenario==1)m.queueMcc({usChub,4});
    else m.device.inlineNotification=[&](CommandId id) {
        if(id.opcode!=SecurityKey.opcode)return;
        if(scenario==3){m.queueMcc({invalidChub,4});m.trace.failAt=m.trace.events.size()+2;return;} // fail's thermal check, then STOP
        m.queueMcc({usChub,4});
    };
    // Firmware echoes the RX-queue marker; production afterSupplicantKey waits for it.
    bool queued=false;
    m.device.pumpNotification=[&]() {
        if(scenario==4 && !queued){queued=true;m.queueMcc({usChub,4});}
        if(m.keyFence.pending() && !m.trace.events.empty() && isCommand(m.trace.events.back(),RxQueueSync)) {
            uint8_t marker[12]={};put32(marker,8);put32(marker+8,u32(m.keyFence.command().data+16));
            check(m.keyFence.complete({marker,sizeof(marker)}),"fixture completes the exact RX-queue marker");
        }
        uint64_t cookie=0;if(m.externalEapol.pending())check(m.externalEapol.complete(1,cookie),"fixture completes EAPOL TX");
    };
    Error result;
    if(scenario==4) {
        m.device.inlineNotification={};
        BSSupplicantEapol eapol={};eapol.cookie=1;eapol.length=8;eapol.noEncrypt=1;
        std::memcpy(eapol.destination,request->peer,6);eapol.data[0]=2;eapol.data[1]=3;eapol.data[3]=4;
        result=m.eapolSupplicant(eapol);
    } else result=m.keySupplicant(*request);
    m.device.pumpNotification={};m.device.inlineNotification={};
    check(m.device.maxDepth<=1 && !m.supplicantOperations,"key/EAPOL helpers never recursively query MCC");
    for(const auto &entry:m.trace.events)check(!isCommand(entry,MccUpdate),"no MCC query from key/EAPOL helper frames or the outer unwind");
    const size_t beforeWatchdog=m.trace.events.size();
    if(scenario==3) {
        check(result==Error::NotReady && !m.enabled && !m.authorized(),"invalid policy cancels the key and tears down before returning");
        const auto *front=m.supplicantChannel.front();check(front!=nullptr,"synchronous cancellation publishes an immediate transition event");
        *event=*front;*generation=m.supplicantChannel.generation();
        check(event->kind!=BS_SUPPLICANT_EVENT_REGULATORY_LOSS && !m.mccRestart.valid && m.supplicantChannel.queued()==2,
              "failed DMA stop retains fatal reset/error events, never forges regulatory recovery or releases quarantined keys");
        return static_cast<int>(result);
    }
    check(result==Error::None && m.enabled && m.authorized() && m.mccWork.pending && m.supplicantChannel.generation()==7 &&
          !m.supplicantChannel.queued() && !m.lossPending,"a valid CHUB never rejects the key/EAPOL call or changes its epoch");
    // The deferred boundary after the call returns: the watchdog refreshes.
    ItlMld::watchdogAction(&m,nullptr);
    check(m.trace.events.size()>beforeWatchdog && isCommand(m.trace.events[beforeWatchdog],MccUpdate) &&
          !m.mccWork.pending,"the watchdog alone performs the deferred query");
    *generation=m.supplicantChannel.generation();std::memset(event,0,sizeof(*event));
    if(scenario!=2) {
        check(m.enabled && m.authorized() && m.keys.materialPresent && *generation==7 && !m.supplicantChannel.queued() &&
              m.trace.events.size()==beforeWatchdog+1,"compatible refresh keeps keys, port and epoch: one query, no stop");
        return static_cast<int>(result);
    }
    {
        const auto *front=m.supplicantChannel.front();
        check(front && m.supplicantChannel.queued()==1 && !m.enabled && !m.authorized() && !m.keys.materialPresent,
              "refresh disabling the operating channel publishes exactly one transition after confirmed stop");
        *event=*front;
        BSSupplicantDisconnected loss={};std::memcpy(&loss,event->data,sizeof(loss));
        check(event->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS && event->frequency==5180 && *generation==8 &&
              loss.previousGeneration==7 && !std::memcmp(loss.peer,request->peer,6) && m.pendingFault==Error::None,
              "typed regulatory loss carries the associated peer, frequency and epoch");
        check(m.mccRestart.valid && m.mccRestart.generation==*generation && !m.mccWork.pending && !m.mccWork.accepting,
              "stopped epoch hands only explicit owner-scoped MCC intent to replacement lease");
        const auto target=m.mccRestart.target;
        check(target.mcc==0x5553 && target.source==4,"the applied firmware MCC/source survives the controlled regulatory restart");
        m.device.inlineNotification={};m.trace.failAt=0;m.trace.events.clear();m.mccWork.reset(true);
        check(m.transport->startFirmware() && m.configureRuntime()==Error::None && !m.mccRestart.valid,
              "fresh firmware consumes restart intent only after GetCurrent");
        unsigned queries=0;bool context=false;
        for(const auto &entry:m.trace.events) {
            if(isCommand(entry,MccUpdate)) {
                check(!context,"all MCC queries precede MAC/link creation");
                if(!queries)check(entry.bytes[0]=='Z' && entry.bytes[1]=='Z' && entry.bytes[2]==16,"restart advertises GetCurrent first");
                else check(u16(entry.bytes.data())==target.mcc && entry.bytes[2]==target.source,"new epoch reapplies only retained MCC/source, no old key request");
                ++queries;
            }
            context|=isCommand(entry,MacConfiguration) || isCommand(entry,LinkConfiguration);
        }
        check(queries==2,"restart executes bounded GetCurrent plus one explicit regulatory intent query");
    }
    return static_cast<int>(result);
}
static void synchronousMccUnwind() {
    BSSupplicantKey request={};request.action=1;request.material[0]=42;
    const uint8_t peer[]={2,20,21,22,23,24};std::memcpy(request.peer,peer,6);
    for(unsigned scenario=0;scenario<5;++scenario){BSSupplicantEvent event={};uint64_t generation=0;
        BSMccInterruptedKey(&request,&event,&generation,scenario);
        check(generation==(scenario==2 || scenario==3?8U:7U),"only a teardown advances exactly one generation; a compatible refresh none");}
    Fixture wrong;auto &m=wrong.m;check(m.supplicantChannel.bind(&m),"restart intent owner binds");
    m.mccRestart={{0x5553,4,ChubAction::RequestUpdate},m.supplicantChannel.generation()+1,true};
    check(m.configureRuntime()==Error::None && !m.mccRestart.valid,"wrong replacement lease discards old restart intent");
    unsigned queries=0;for(const auto &entry:m.trace.events)queries+=isCommand(entry,MccUpdate);
    check(queries==1,"stale owner/lease cannot reapply a retained target");
}

static BSSupplicantRadio radioRequest(const ItlMld &m,uint32_t intent) {
    BSSupplicantRadio request={};request.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(request.lease),m.supplicantChannel.generation()};
    request.intent=intent;return request;
}
static BSSupplicantRadioStatus radioObserved(const ItlMld &m) {BSSupplicantRadioStatus s={};m.radioStatus(s);return s;}
static bool traced(const ItlMld &m,const char *kind) {for(const auto &e:m.trace.events)if(e.kind==kind)return true;return false;}
// Surface regression (kit074): wpa_supplicant clears keys immediately after
// binding, while firmware is stopped and no MCC policy exists. That removal
// must succeed without commands; a rejection made the backend close its lease.
static void idleKeyClear() {
    Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"idle owner binds with firmware stopped");
    m.enabled=false;m.mccWork.reset(); // as disable() leaves stopped firmware
    check(!m.enabled && m.policyBlocked(),"stopped firmware has no applied regulatory policy");
    const auto g=m.supplicantChannel.generation();m.trace.events.clear();
    // Upstream wpa_clear_keys: broadcast group slots 0..5, then the pairwise slot.
    for(uint32_t index=0;index<7;++index) {
        BSSupplicantKey clear={};clear.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(clear.lease),g};
        if(index<6){clear.index=index;clear.group=1;std::memset(clear.peer,0xff,6);}
        else {const uint8_t peer[]={2,20,21,22,23,24};std::memcpy(clear.peer,peer,6);}
        check(m.keySupplicant(clear)==Error::None,"idle clear of never-installed key succeeds");
    }
    check(!traced(m,"command") && !m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() &&
          !m.supplicantOperations && !m.lossPending,"idle clears send nothing, start nothing and keep the lease");
    BSSupplicantKey install={};install.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(install.lease),g};install.action=1;install.material[0]=42;
    const uint8_t peer[]={2,20,21,22,23,24};std::memcpy(install.peer,peer,6);
    check(m.keySupplicant(install)==Error::NotReady && !traced(m,"command"),"install without applied policy stays refused");
}
static bool transmitted(const ItlMld &m) {
    for(const auto &e:m.trace.events)if(e.kind=="management-queue" || e.kind=="data-queue" || isCommand(e,SecurityKey) ||
        isCommand(e,ScanRequest) || isCommand(e,SessionProtection))return true;
    return false;
}
// Verifies the exact single RADIO_OFF event that opens the stopped epoch.
static void checkRadioOff(const ItlMld &m,uint64_t previous,const uint8_t *peer,uint32_t frequency,const char *label) {
    const auto *event=m.supplicantChannel.front();BSSupplicantDisconnected loss={};
    check(event && m.supplicantChannel.queued()==1 && event->kind==BS_SUPPLICANT_EVENT_RADIO_OFF &&
          event->length==sizeof(loss) && event->frequency==frequency && !event->flags &&
          event->generation==previous+1 && m.supplicantChannel.generation()==previous+1,label);
    std::memcpy(&loss,event->data,sizeof(loss));
    static const uint8_t zero[6]={};
    check(loss.previousGeneration==previous && loss.source==BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF &&
          loss.reason==BS_SUPPLICANT_RADIO_OFF_REASON && !loss.reserved[0] && !loss.reserved[1] &&
          !std::memcmp(loss.peer,peer?peer:zero,6),"radio-off loss records exact epoch, source, reason and peer");
    const auto s=radioObserved(m);
    check(s.version==BS_SUPPLICANT_ABI_VERSION && s.size==sizeof(s) && s.intent==BS_SUPPLICANT_RADIO_INTENT_OFF &&
          s.state==BS_SUPPLICANT_RADIO_STATE_OFF && !s.firmwareRunning && !s.failure && s.bound &&
          s.hardwareKill==BS_SUPPLICANT_RFKILL_UNKNOWN && s.generation==previous+1,"confirmed stop is reported OFF, RF-kill unread");
    check(!m.enabled && !m.station && !m.scanning && !m.authorized() && !m.externalSecurity.open && !m.lossPending &&
          !m.keys.materialPresent,"OFF leaves no traffic, keys or active runtime");
}
static void radioOffStates() {
    // Associated: authorized traffic with installed PTK/GTK and queued output.
    {
        Fixture f;auto &m=f.m;connected(f);m.radio.ic_if.if_snd.count=4;m.radio.ic_mgtq.count=1;
        const auto g=m.supplicantChannel.generation();const auto freed=freedPackets;
        check(m.authorized(),"associated fixture starts with authorized traffic");
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner OFF while associated");
        checkRadioOff(m,g,f.node.ni_bssid,2412,"associated OFF publishes typed peer loss after confirmed stop");
        check(freedPackets==freed+5 && !m.radio.ic_if.if_snd.count,"queued Ethernet/management output discarded, never sent");
        check(!transmitted(m) && !traced(m,"command"),"OFF sends no deauthentication, key or other firmware command");
        check(m.trace.events.size()>=4 && m.trace.events[0].kind=="stop" && m.trace.events[1].kind=="release-management" &&
              m.trace.events[2].kind=="release-data" && m.trace.events[1].bytes[0]==1 && m.trace.events[3].kind=="keys-reset",
              "DMA stop is confirmed before queue release and key erasure");
        check(m.pendingFault==Error::None && m.watchdogClock.cancelled && m.txClock.cancelled && m.stateClock.cancelled,
              "radio-off is not a firmware fault and leaves no armed timers");
        const auto events=m.trace.events.size();
        check(m.activateRuntime()==Error::NotReady && m.trace.events.size()==events,"OFF intent blocks every firmware start");
        m.enabled=false;check(!m.authorized() && m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None &&
              m.supplicantChannel.generation()==g+1 && m.trace.events.size()==events,"repeated OFF is idempotent: no epoch, stop or event");
    }
    // Idle with firmware already stopped (e.g. after DISCONNECT): still a typed epoch.
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"idle owner binds");m.enabled=false;
        const auto g=m.supplicantChannel.generation();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner OFF while idle");
        checkRadioOff(m,g,nullptr,0,"idle OFF invents no peer or frequency");
    }
    // Discovery: an in-flight scan is cancelled, no SCAN_DONE is fabricated.
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"scan owner binds");m.scanning=true;m.scanTicks=10;
        const auto g=m.supplicantChannel.generation();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner OFF while scanning");
        checkRadioOff(m,g,nullptr,0,"scan OFF replaces discovery with one radio-off event");
        check(!m.scanTicks,"scan watchdog disarmed");
    }
    // Authenticating: selected AP, no association yet.
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"auth owner binds");
        m.externalAuth.chosen=true;m.externalAuth.value.frequency=5180;std::memcpy(m.externalAuth.value.bssid,f.node.ni_bssid,6);
        m.station=m.phy=m.sessionRequested=m.authenticationPending=true;m.sessionTicks=5;
        const auto g=m.supplicantChannel.generation();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner OFF while authenticating");
        checkRadioOff(m,g,f.node.ni_bssid,5180,"authentication OFF identifies selected AP");
        check(!m.externalAuth.selected() && !m.sessionTicks,"selection and protection waits are discarded");
    }
    // Mid key installation: PTK installed, GTK and port authorization pending.
    {
        Fixture f;auto &m=f.m;connected(f);
        check(m.externalSecurity.port(0,m.keys)==Error::None && m.keys.remove(1,true,nullptr,[](void *,const wire::SecurityKey &){return Error::None;})==Error::None &&
              m.keys.active(0,false) && !m.keys.active(1,true) && !m.authorized(),"handshake fixture has PTK only, port closed");
        const auto g=m.supplicantChannel.generation();
        // A key/EAPOL helper on the stack can never be torn down underneath.
        m.supplicantOperations=1;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::Busy && m.enabled &&
              m.keys.materialPresent && m.supplicantChannel.generation()==g && m.trace.events.empty() &&
              radioObserved(m).state==BS_SUPPLICANT_RADIO_STATE_ON,"OFF inside an outer operation is refused without side effects");
        m.supplicantOperations=0;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner OFF between key installs");
        checkRadioOff(m,g,f.node.ni_bssid,2412,"mid-handshake OFF retires the partial key set");
        check(!m.keys.active(0,false) && !traced(m,"command"),"PTK erased locally after stop, no key command sent");
    }
}
static void radioOnAndCycles() {
    Fixture f;auto &m=f.m;connected(f);
    const auto g=m.supplicantChannel.generation();
    for(unsigned cycle=0;cycle<3;++cycle) {
        m.trace.events.clear();m.supplicantChannel.pop();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"cycle OFF");
        checkRadioOff(m,g+cycle,cycle?nullptr:f.node.ni_bssid,cycle?0:2412,"each OFF opens exactly one stopped epoch");
        m.supplicantChannel.pop();m.trace.events.clear();
        const auto before=m.trace.epoch;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None,"owner ON");
        check(m.enabled && m.supplicantChannel.generation()==g+cycle+1 && !m.supplicantChannel.queued() && m.trace.epoch==before+1,
              "ON starts fresh firmware within the stopped epoch, publishing nothing");
        const auto &e=m.trace.events;
        check(e.size()>=5 && e[0].kind=="thermal" && e[1].kind=="start" && e[2].kind=="initialize-phy" && e[3].kind=="load-nvm",
              "ON performs the normal start/PHY/NVM sequence");
        check(isDebugToken(e[4]),"ON sends the debug-assert token as the first runtime command");
        unsigned queries=0;bool ctdp=false,context=false;size_t mac=0;
        for(size_t i=0;i<e.size();++i) {
            ctdp|=isCommand(e[i],CtdpConfiguration);
            if(isCommand(e[i],MccUpdate)){check(ctdp && !context,"cTDP/SAR precede MCC; MCC precedes contexts");++queries;}
            if(isCommand(e[i],MacConfiguration)){context=true;mac=i;}
            check(!isCommand(e[i],SecurityKey) && e[i].kind!="management-queue" && e[i].kind!="data-queue","ON never replays keys or TX");
        }
        check(ctdp && mac && checks && e.size()==mac+4,"MAC ADD, LINK ADD, MAC power, open ERP end the runtime configuration");
        checkLink(e[mac+3],4);
        checkLink(e[mac+1],0);check(isCommand(e[mac+2],MacPowerTable) && e[mac+2].bytes==linuxMacPower(),"ON resends Linux MAC power");
        // Every OFF here follows running firmware with applied policy, so (as
        // Linux replays the last MCC on start) ON reapplies only that country.
        check(queries==2,"MCC GetCurrent plus retained owner MCC intent");
        const auto first=std::find_if(e.begin(),e.end(),[](const Event &x){return isCommand(x,MccUpdate);});
        check(first->bytes[2]==16 && u16((first+1)->bytes.data())==0x504a && (first+1)->bytes[2]==4,"GetCurrent, then the applied country/source");
        const auto s=radioObserved(m);
        check(s.intent==BS_SUPPLICANT_RADIO_INTENT_ON && s.state==BS_SUPPLICANT_RADIO_STATE_ON && s.firmwareRunning && !s.failure,"ON is observed ON with firmware running");
        check(!m.keys.materialPresent && !m.authorized() && !m.station && !m.phy,"ON restores no keys, station or authorization");
        const auto events=m.trace.events.size();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None && m.trace.events.size()==events &&
              m.supplicantChannel.generation()==g+cycle+1,"repeated ON is idempotent");
    }
}
static void radioPendingPolicy() {
    // A country update pending at OFF is handed to ON as owner MCC intent.
    {
        Fixture f;auto &m=f.m;connected(f);m.queueMcc({caChub,4});
        check(m.mccWork.pending && !m.policyBlocked() && m.authorized(),"pending refresh leaves the applied map in force");
        const auto g=m.supplicantChannel.generation();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"OFF with pending policy");
        checkRadioOff(m,g,f.node.ni_bssid,2412,"pending policy does not change radio-off typing");
        check(m.mccRestart.valid && m.mccRestart.generation==g+1 && m.mccRestart.target.mcc==0x4341 && m.mccRestart.target.source==3 &&
              !m.mccWork.pending,"latest pending MCC/source retained for this owner's stopped epoch");
        m.supplicantChannel.pop();m.trace.events.clear();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None && m.enabled && !m.mccRestart.valid,"ON consumes retained policy");
        std::vector<const Event *> queries;for(const auto &e:m.trace.events)if(isCommand(e,MccUpdate))queries.push_back(&e);
        check(queries.size()==2 && queries[0]->bytes[2]==16 && u16(queries[1]->bytes.data())==0x4341 && queries[1]->bytes[2]==3,
              "ON advertises GetCurrent, then applies the pending country before MAC/link creation");
    }
    // A policy notification during ON startup is refreshed in place afterwards
    // (kit079: previously several firmware stops before the first scan).
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"policy owner binds");m.enabled=false;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"OFF before ON-time policy update");
        m.supplicantChannel.pop();m.trace.events.clear();const auto g=m.supplicantChannel.generation();
        bool injected=false;
        m.device.inlineNotification=[&](CommandId id){if(id.opcode==0x98 && !injected){injected=true;m.queueMcc({usChub,4});}};
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None,"ON accepted despite startup policy update");
        m.device.inlineNotification={};
        check(injected && m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() &&
              m.mccWork.pending && m.watchdogClock.delay==0,"startup policy update keeps the ON epoch and schedules the refresh");
        const auto stops=std::count_if(m.trace.events.begin(),m.trace.events.end(),[](const Event &e){return e.kind=="stop";});
        ItlMld::watchdogAction(&m,nullptr);
        check(m.enabled && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() && !m.mccWork.pending &&
              isCommand(m.trace.events.back(),MccUpdate) && u16(m.trace.events.back().bytes.data())==0x5553 &&
              std::count_if(m.trace.events.begin(),m.trace.events.end(),[](const Event &e){return e.kind=="stop";})==stops,
              "watchdog applies the startup CHUB in place without stopping firmware");
        const auto s=radioObserved(m);
        check(s.intent==BS_SUPPLICANT_RADIO_INTENT_ON && s.state==BS_SUPPLICANT_RADIO_STATE_ON && s.firmwareRunning && !s.failure &&
              !m.mccRestart.valid,"ON stays observed ON with firmware running; no restart intent is needed");
    }
}
static void radioFailures() {
    // Unconfirmed DMA stop: quarantine, fatal error, never OFF.
    {
        Fixture f;auto &m=f.m;connected(f);const auto g=m.supplicantChannel.generation();m.trace.failAt=1;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::Timeout,"failed hardware stop rejected");
        const auto s=radioObserved(m);
        check(s.state==BS_SUPPLICANT_RADIO_STATE_FAILED && s.intent==BS_SUPPLICANT_RADIO_INTENT_OFF && s.failure==unsigned(Error::Timeout),
              "failed stop is FAILED, never OFF");
        check(m.supplicantChannel.queued()==2 && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_STATE &&
              m.supplicantChannel.generation()==g+1,"generic reset plus fatal error remain; no radio-off adoption event");
        m.supplicantChannel.pop();
        check(m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_ERROR,"fatal error published");
        check(m.keys.materialPresent && !m.trace.events[1].bytes[0] && !m.trace.events[2].bytes[0] && !traced(m,"keys-reset"),
              "quarantined DMA keeps queue/key ownership");
        const auto events=m.trace.events.size();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::NotReady &&
              m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::NotReady && m.trace.events.size()==events,
              "quarantine refuses ON and OFF without touching hardware");
        check(m.activateRuntime()==Error::NotReady && !traced(m,"start"),"quarantined firmware never restarts");
        m.radioPower.succeeded(); // e.g. a later binding clears transition history
        check(radioObserved(m).state==BS_SUPPLICANT_RADIO_STATE_FAILED,"quarantine alone keeps FAILED");
    }
    // A failed stop from DISCONNECT (not a radio request) is still never ON/OFF.
    {
        Fixture f;auto &m=f.m;connected(f);m.trace.failAt=1;
        check(!m.disable() && !m.radioPower.failure(),"ordinary reset with failed DMA stop");
        const auto s=radioObserved(m);
        check(s.state==BS_SUPPLICANT_RADIO_STATE_FAILED && s.intent==BS_SUPPLICANT_RADIO_INTENT_ON && !s.failure,
              "quarantine after DISCONNECT is FAILED, never reported ON or OFF");
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::NotReady && !m.radioPower.off(),
              "OFF cannot be claimed over quarantined DMA");
    }
    // ON refused during thermal holdoff: nothing touched, prior OFF intent kept.
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"holdoff owner binds");m.enabled=false;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"OFF before holdoff");
        m.supplicantChannel.pop();m.trace.events.clear();m.thermalHoldoff.held=true;const auto g=m.supplicantChannel.generation();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::Busy && !traced(m,"start") &&
              m.supplicantChannel.generation()==g && radioObserved(m).state==BS_SUPPLICANT_RADIO_STATE_OFF &&
              radioObserved(m).intent==BS_SUPPLICANT_RADIO_INTENT_OFF,"refused ON leaves the radio confirmed OFF");
    }
    // ON with failing firmware start: fault teardown, fatal for the lease, FAILED.
    {
        Fixture f;auto &m=f.m;check(m.supplicantChannel.bind(&m),"start-failure owner binds");m.enabled=false;
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"OFF before failing ON");
        m.supplicantChannel.pop();m.trace.events.clear();const auto g=m.supplicantChannel.generation();
        m.trace.failAt=2; // thermal check, then firmware start
        const auto result=m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON));
        const auto s=radioObserved(m);
        check(result==Error::Firmware && s.state==BS_SUPPLICANT_RADIO_STATE_FAILED && s.intent==BS_SUPPLICANT_RADIO_INTENT_ON &&
              s.failure==unsigned(Error::Firmware) && !s.firmwareRunning,"failed ON is FAILED, not ON or OFF");
        check(m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==2,"failed ON publishes reset/fatal error only");
        m.supplicantChannel.pop();check(m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_ERROR,"failed ON is fatal for this lease");
    }
    // Owner/lease and request validation.
    {
        Fixture f;auto &m=f.m;int other=0;
        auto request=radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF);
        check(m.radioSupplicant(request)==Error::NotReady && !m.radioPower.off(),"unbound radio request rejected");
        check(m.supplicantChannel.bind(&m),"lease owner binds");request=radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF);
        check(m.supplicantChannel.accepts(&m,request.lease) && !m.supplicantChannel.accepts(&other,request.lease),"only the bound owner's lease is accepted");
        auto stale=request;--stale.lease.generation;check(!m.supplicantChannel.accepts(&m,stale.lease),"stale lease rejected");
        auto bad=request;bad.reserved=1;check(m.radioSupplicant(bad)==Error::Invalid,"nonzero reserved rejected");
        bad=request;bad.intent=2;check(m.radioSupplicant(bad)==Error::Invalid && !m.radioPower.off() && m.trace.events.empty(),"unknown intent rejected without effect");
        // Intent belongs to the owner, but survives the owner's departure.
        check(m.radioSupplicant(request)==Error::None,"owner OFF");m.supplicantChannel.unbind(&m);
        const auto s=radioObserved(m);
        check(!s.bound && s.intent==BS_SUPPLICANT_RADIO_INTENT_OFF && s.state==BS_SUPPLICANT_RADIO_STATE_OFF,"unbound observer still sees OFF");
        check(m.activateRuntime()==Error::NotReady && !traced(m,"start"),"service exit does not re-enable radio for legacy paths");
        check(m.supplicantChannel.bind(&other) && m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None &&
              m.enabled,"next bound owner explicitly turns radio ON");
    }
}
// Coupled with the real userspace backend: everything below the substituted
// IPC is exact production radioSupplicant/connectionLost/finishConnectionLoss/
// disable/activateRuntime/configureRuntime with real channel/key/security owners.
static Fixture *bridgeRadio=nullptr;
extern "C" int BSRadioKernel(const BSSupplicantRadio *request,const uint8_t *peer,uint32_t frequency,unsigned scenario,
                             BSSupplicantEvent *event,uint64_t *generation,BSSupplicantRadioStatus *status) {
    if(!bridgeRadio) {
        bridgeRadio=new Fixture;auto &m=bridgeRadio->m;
        if(peer){std::memcpy(bridgeRadio->node.ni_bssid,peer,6);connected(*bridgeRadio);}
        else check(m.supplicantChannel.bind(&m),"bridge owner binds");
        while(m.supplicantChannel.generation()<request->lease.generation)m.supplicantChannel.advance();
        m.externalAuth.value.frequency=frequency;
    }
    auto &m=bridgeRadio->m;
    if(scenario==1)m.trace.failAt=m.trace.events.size()+1; // fail the next DMA stop
    if(!m.supplicantChannel.accepts(&m,request->lease))return int(Error::Invalid)+100; // user-client NotPermitted
    const auto result=m.radioSupplicant(*request);
    m.trace.failAt=0;
    *generation=m.supplicantChannel.generation();std::memset(event,0,sizeof(*event));
    if(const auto *front=m.supplicantChannel.front()){*event=*front;}
    while(m.supplicantChannel.queued())m.supplicantChannel.pop();
    m.radioStatus(*status);
    return static_cast<int>(result);
}
extern "C" void BSRadioKernelReset(void){delete bridgeRadio;bridgeRadio=nullptr;}
#ifndef BIGSURF_MCC_BACKEND_BRIDGE
// Surface kit080 (build/wifi-nuc-association-018): connected to the NUC AP,
// the AP goes down (deauthentication reason 3), the backend adopts the
// DISCONNECTED epoch and upstream scans 0.5 s later, then every second for the
// 40 s the AP is absent. Production connectionLost/finishConnectionLoss/disable
// /scanSupplicant/activateRuntime/configureRuntime/fail; the transport start/
// stop and the PHY init (INIT_EXTENDED_CFG + PHY_CFG) are the substituted
// boundaries, so "initialize-phy" stands for the Init command.
static BSSupplicantDisconnected apDeauth(const Fixture &f) {
    BSSupplicantDisconnected loss={};loss.source=0;loss.reason=3;std::memcpy(loss.peer,f.node.ni_bssid,6);return loss;
}
// Init is sent only as the first operation of a freshly started firmware
// epoch, and only after the firmware that executed earlier commands was stopped.
static bool initOnlyAfterFreshStart(const std::vector<Event> &events) {
    bool stoppedSinceCommand=true;unsigned lastCommandEpoch=0;
    for(size_t i=0;i<events.size();++i) {
        const auto &e=events[i];
        if(e.kind=="command"){stoppedSinceCommand=false;lastCommandEpoch=e.epoch;}
        if(e.kind=="stop")stoppedSinceCommand=true;
        if(e.kind=="initialize-phy" &&
           (!i || events[i-1].kind!="start" || !stoppedSinceCommand || (lastCommandEpoch && e.epoch<=lastCommandEpoch)))return false;
    }
    return true;
}
static void deauthenticatedAp(Fixture &f) {
    auto &m=f.m;connected(f);m.stackNewState=[](Radio *,int,int){return 0;};
    const auto g=m.supplicantChannel.generation();
    m.connectionLost(apDeauth(f),2412);
    check(!m.enabled && !m.lossPending && countKind(m,"stop")==1 && traced(m,"keys-reset") &&
          m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1 &&
          m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_DISCONNECTED,"AP deauthentication stops firmware and types the epoch");
    BSSupplicantDisconnected published={};std::memcpy(&published,m.supplicantChannel.front()->data,sizeof(published));
    check(published.previousGeneration==g && published.reason==3 && !published.source,"backend adopts the remote deauthentication");
    m.supplicantChannel.pop();
}
// #947 production powerDown/powerUp: the sleep stop is mac80211's quiesce
// and drv_stop with no event; the wake publishes one recovery epoch.
static void sleepPower() {
    {
        Fixture f;auto &m=f.m;connected(f);m.stackNewState=[](Radio *,int,int){return 0;};
        m.device.running=true;const auto g=m.supplicantChannel.generation();
        m.watchdogTimer->setTimeoutMS(100);m.stateTimer->setTimeoutMS(0);m.txTimer->setTimeoutMS(0);m.roamHold=true;m.roamTimer->setTimeoutMS(5);
        const unsigned watchdog=m.watchdogClock.cancelled,state=m.stateClock.cancelled,tx=m.txClock.cancelled,roam=m.roamClock.cancelled;
        check(m.powerDown(),"sleep stop acknowledges the DMA stop");
        check(m.watchdogClock.cancelled>watchdog && m.stateClock.cancelled>state && m.txClock.cancelled>tx && m.roamClock.cancelled>roam &&
              !m.roamHold,"sleep stop cancels the watchdog, state, tx and roam timers");
        check(countKind(m,"stop")==1 && !m.device.running && !m.enabled && traced(m,"keys-reset"),"sleep stop stops the firmware and its DMA");
        check(m.sleeping && m.supplicantChannel.bound() && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued(),
              "sleep stop pushes no event and keeps the lease and its epoch");
        const auto starts=countKind(m,"start");
        check(m.enable()==Error::NotReady && m.activateRuntime(true)==Error::NotReady,"enable and firmware start refused while sleeping");
        const auto request=scanRequest(m);m.scanSupplicant(&request);
        check(countKind(m,"start")==starts && !m.enabled && !m.device.running,"no firmware start while sleeping");
        m.powerUp();
        check(!m.sleeping && m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1 &&
              m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,"wake publishes exactly one recovery epoch");
        BSSupplicantRecovery recovery={};std::memcpy(&recovery,m.supplicantChannel.front()->data,sizeof(recovery));
        check(recovery.previousGeneration==g && recovery.attempt==1 && recovery.reason==BS_SUPPLICANT_RECOVERY_FIRMWARE,
              "the wake epoch names the sleeping lease's epoch");
        m.powerUp();
        check(m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1,"a second power-on publishes nothing");
        m.supplicantChannel.pop(); // backend recovery: INTERFACE_DISABLED/ENABLED, then a scan
        const auto again=scanRequest(m);
        check(m.scanSupplicant(&again)==Error::None && m.enabled && countKind(m,"start")==starts+1 && !m.restartAfterFault,
              "the supplicant's recovery scan restarts the firmware once");
    }
    {
        // No supplicant: a legacy interface that was up comes back up.
        Fixture f;auto &m=f.m;m.stackNewState=[](Radio *,int,int){return 0;};m.device.running=true;
        check(m.powerDown() && !m.enabled && countKind(m,"stop")==1,"unbound sleep stop");
        m.powerUp();
        check(!m.sleeping && m.enabled && countKind(m,"start")==1 && !m.supplicantChannel.queued(),"unbound wake enables the interface again");
    }
}
static void apLossRescan() {
    // 1. Immediate rescan: a full fresh start, then the scan, no fault.
    {
        Fixture f;auto &m=f.m;deauthenticatedAp(f);const auto g=m.supplicantChannel.generation();
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None && m.enabled && m.scanQueued,"immediate upstream rescan restarts firmware");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && isCommand(m.trace.events.back(),ScanRequest),"scan submitted on the fresh epoch");
        check(initOnlyAfterFreshStart(m.trace.events) && countKind(m,"start")==1 && countKind(m,"initialize-phy")==1,
              "Init only after confirmed stop and a fresh firmware start");
        uint64_t value=0;
        check(m.supplicantChannel.generation()==g && !m.supplicantChannel.queued() && !lastProperty(m.owner,"RuntimeFailure",value) &&
              !lastProperty(m.owner,"LastRuntimeFault",value),"rescan after the loss publishes no fault");
        // 2. The AP stays away for 40 s: one scan per second, ten watchdog
        // ticks each. Completion arrives through notification() (not part
        // of this fixture), modelled by clearing the in-flight scan.
        const auto events=m.trace.events.size();
        for(unsigned second=0;second<40;++second) {
            m.scanning=false;m.scanTicks=0;
            for(unsigned tick=0;tick<10;++tick)ItlMld::watchdogAction(&m,nullptr);
            const auto again=scanRequest(m);
            check(m.scanSupplicant(&again)==Error::None,"repeated scan accepted while the AP is absent");
            ItlMld::stateAction(&m,nullptr);check(m.scanning,"repeated scan submitted");
        }
        size_t scans=0,other=0;
        for(size_t i=events;i<m.trace.events.size();++i) {
            const auto &e=m.trace.events[i];
            if(isCommand(e,ScanRequest))++scans;else if(e.kind!="thermal")++other;
        }
        check(scans==40 && !other && m.enabled && !m.lossPending && m.supplicantChannel.generation()==g && !m.supplicantChannel.queued(),
              "40 s absence: forty scans on one firmware epoch, no stop, start or fault");
    }
    // 3. The kit080 fault: the first command after a fresh ALIVE (Init)
    // returns a firmware assert. Bounded recovery, not a terminal lease.
    {
        Fixture f;auto &m=f.m;deauthenticatedAp(f);const auto g=m.supplicantChannel.generation();
        m.trace.failAt=m.trace.events.size()+3; // thermal check, start, Init
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::Firmware,"Init assert fails the scan request");
        check(m.trace.events[m.trace.failAt-1].kind=="initialize-phy" && m.trace.events[m.trace.failAt-2].kind=="start",
              "the fault is the first operation of the fresh epoch");
        const auto fault=m.trace.failAt;m.trace.failAt=0;
        bool stopped=false,commanded=false;
        for(size_t i=fault;i<m.trace.events.size();++i){stopped|=m.trace.events[i].kind=="stop";commanded|=m.trace.events[i].kind=="command";}
        check(!m.enabled && !m.lossPending && stopped && !commanded && countKind(m,"stop")==2,
              "faulted start is stopped; nothing else is sent to that firmware");
        check(m.supplicantChannel.bound() && m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1 &&
              m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,"start fault publishes a recovery epoch, not ERROR");
        BSSupplicantRecovery recovery={};std::memcpy(&recovery,m.supplicantChannel.front()->data,sizeof(recovery));
        check(recovery.previousGeneration==g && recovery.attempt==1 && recovery.reason==BS_SUPPLICANT_RECOVERY_FIRMWARE,
              "recovery names the scan's epoch and spends attempt 1");
        uint64_t value=0;
        check(m.restartAfterFault && !lastProperty(m.owner,"RuntimeFailure",value) &&
              lastProperty(m.owner,"RecoveryBudgetExhausted",value) && !value &&
              lastProperty(m.owner,"LastRuntimeFault",value) && value==unsigned(Error::Firmware),"budget not exhausted; no terminal failure");
        m.supplicantChannel.pop(); // backend recovery: INTERFACE_DISABLED/ENABLED, then a scan
        const auto again=scanRequest(m);
        check(m.scanSupplicant(&again)==Error::None && m.enabled && !m.restartAfterFault,"recovered epoch starts firmware again");
        ItlMld::stateAction(&m,nullptr);
        check(m.scanning && isCommand(m.trace.events.back(),ScanRequest) && initOnlyAfterFreshStart(m.trace.events),
              "recovered scan runs after a fresh start");
    }
    // 4. A start that keeps faulting is bounded: three recoveries, then the
    // fourth fault is terminal for the lease (RecoveryBudgetExhausted).
    {
        Fixture f;auto &m=f.m;deauthenticatedAp(f);
        for(unsigned attempt=1;attempt<=4;++attempt) {
            const auto g=m.supplicantChannel.generation();
            m.trace.failAt=m.trace.events.size()+3;
            const auto request=scanRequest(m);check(m.scanSupplicant(&request)==Error::Firmware,"repeated Init fault");
            m.trace.failAt=0;
            check(m.supplicantChannel.generation()==g+1 && !m.enabled,"every faulted start is stopped and retyped");
            if(attempt<4) {
                check(m.supplicantChannel.queued()==1 && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,"bounded recovery");
                BSSupplicantRecovery recovery={};std::memcpy(&recovery,m.supplicantChannel.front()->data,sizeof(recovery));
                check(recovery.attempt==attempt,"attempt counts within the window");
                m.supplicantChannel.pop();
            } else {
                check(m.supplicantChannel.queued()==2 && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_STATE,"exhausted: reset then fatal");
                m.supplicantChannel.pop();
                uint64_t value=0;
                check(m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_ERROR &&
                      m.supplicantChannel.front()->flags==unsigned(Error::Firmware) &&
                      lastProperty(m.owner,"RuntimeFailure",value) && value==unsigned(Error::Firmware) &&
                      lastProperty(m.owner,"RecoveryBudgetExhausted",value) && value,"fourth fault is terminal and says so");
            }
        }
        check(countKind(m,"start")==4 && initOnlyAfterFreshStart(m.trace.events),"exactly four bounded starts, each fresh");
        check(m.device.abandonTopResetCalls==1 && !m.device.topResetPrepared,
              "fourth-attempt budget rejection abandons any pre-reset peer ownership exactly once");
    }
}
// Surface (ee67ccc): a user scan while associated on WPA2 failed at once. Linux
// scans with the link active (mld/scan.c:iwl_mld_get_scan_type WILD: max out
// 120, suspend 30) and leaves the station, keys and port alone; DISCONNECT
// aborts it with SCAN_ABORT_UMAC (iwl_mld_scan_stop) before deauthenticating.
static bool connectionIntact(const ItlMld &m,const Fixture &f,uint64_t generation) {
    return m.enabled && m.station && m.radio.ic_state==IEEE80211_S_RUN && m.radio.ic_bss==&f.node &&
        m.radio.ic_bss->ni_port_valid==1 && m.radio.ic_bss->ni_associd==0xc123 && m.externalSecurity.open && m.authorized() &&
        m.keys.active(0,false) && m.keys.active(1,true) && m.keys.materialPresent && !m.lossPending &&
        m.supplicantChannel.generation()==generation && !m.supplicantChannel.queued();
}
static void connectedScan() {
    {
        Fixture f;auto &m=f.m;connected(f);m.stackNewState=[](Radio *,int,int){check(false,"connected scan never enters net80211 SCAN");return 0;};
        m.radio.ic_des_esslen=3;const auto g=m.supplicantChannel.generation();const auto armed=m.stateClock.armed;
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None,"scan accepted while associated");
        check(m.scanning && !m.scanQueued && m.stateClock.armed==armed && m.trace.events.size()==1 &&
              isCommand(m.trace.events[0],ScanRequest),"connected scan is one direct firmware request, no state transition");
        check(m.scanScratch.general.maxOut[0]==120 && m.scanScratch.general.suspend[0]==30 &&
              !m.scanScratch.general.maxOut[1] && !m.scanScratch.general.suspend[1],"connected scan uses Linux WILD timing");
        check(connectionIntact(m,f,g) && m.radio.ic_des_esslen==3,"association, keys, port and net80211 RUN unchanged by the scan");
        check(m.scanTicks==150 && m.connectedScans.count==1 && m.connectedScans.running && m.scanTypeCounts[1]==1,
              "an idle link's scan is timed as one connected WILD scan");
        const auto again=scanRequest(m);
        check(m.scanSupplicant(&again)==Error::Busy && m.trace.events.size()==1,"one scan at a time");
        m.scanning=false;m.scanTicks=0; // SCAN_COMPLETE (notification(), not part of this fixture)
        check(connectionIntact(m,f,g),"completion leaves the connection as it was");
        const auto next=scanRequest(m);
        check(m.scanSupplicant(&next)==Error::None && m.scanning && connectionIntact(m,f,g),"next connected scan accepted");
    }
    for(unsigned percent:{30U,80U}) {
        // iwl_mld_get_scan_type: the load measured from the firmware's
        // statistics selects MILD above 10% air time and FRAGMENTED above
        // 50%, with a watchdog that covers the slower scan.
        Fixture f;auto &m=f.m;connected(f);const auto g=m.supplicantChannel.generation();
        uint8_t stats[4+28]={};put32(stats,1000000);m.trafficLoad.update({stats,sizeof(stats)},0);
        put32(stats,6000000);put32(stats+8,percent*50000);m.trafficLoad.update({stats,sizeof(stats)},0);
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::None && m.scanning && connectionIntact(m,f,g),"scan accepted on a loaded link");
        const auto &general=m.scanScratch.general;
        if(percent==30)check(general.maxOut[0]==120 && general.suspend[0]==120 && !general.fragments[0] && m.scanTicks==300 &&
                             m.scanTypeCounts[2]==1,"medium load: MILD timing");
        else check(general.maxOut[0]==44 && general.suspend[0]==95 && general.fragments[0]==3 && (general.flags&(1U<<3)) &&
                   m.scanTicks==600 && m.scanTypeCounts[3]==1,"high load: FRAGMENTED timing");
        // A connection loss stops the firmware under the scan: no completion.
        m.connectionLost(apDeauth(f),2412);
        check(!m.enabled && !m.scanning && m.scanUnreported==1 && !m.scanDisconnectAborts && !m.connectedScans.running &&
              m.trafficLoad.level()==TrafficLoad::Level::Low,"a loss ends the scan unreported and resets the load");
    }
    {
        // Authentication/association in flight still refuses, as mac80211 does.
        Fixture f;auto &m=f.m;connected(f);m.externalAssociation.connected=false;
        const auto request=scanRequest(m);
        check(m.scanSupplicant(&request)==Error::Busy && !m.scanning && m.trace.events.empty(),"scan refused before association completes");
    }
    for(unsigned status=0;status<3;++status) {
        // DISCONNECT while scanning: abort (wait for completion unless
        // NOT_FOUND), then the deauthentication frame, then the stop.
        Fixture f;auto &m=f.m;connected(f);const auto g=m.supplicantChannel.generation();
        const auto request=scanRequest(m);check(m.scanSupplicant(&request)==Error::None,"scan before disconnect");
        const auto uid=m.scanUid;bool aborted=false,completed=false;
        m.device.pumpNotification=[&]() {
            if(aborted && m.scanning && status==0){m.scanning=false;completed=true;} // SCAN_COMPLETE (aborted)
            if(m.externalDisconnect.pending())m.externalDisconnect.complete(1);
        };
        m.device.inlineNotification=[&](CommandId id){if(id.group==ScanAbort.group && id.opcode==ScanAbort.opcode)aborted=true;};
        // 0 SUCCESS, 1 the abort command fails (no wait), 2 NOT_FOUND (no wait).
        m.device.reply=[&](CommandId id,uint8_t *response,size_t &size) {
            if(id.group!=ScanAbort.group || id.opcode!=ScanAbort.opcode)return Error::None;
            if(status==1)return Error::Timeout;
            check(size>=4,"abort reply fits");std::memset(response,0,4);put32(response,status==2?2:0);size=4;return Error::None;
        };
        BSSupplicantDeauthenticate deauth={};deauth.reason=3;std::memcpy(deauth.peer,f.node.ni_bssid,6);
        check(m.deauthenticateSupplicant(deauth)==Error::None,"disconnect during a connected scan");
        size_t abortAt=0,frameAt=0,stopAt=0;
        for(size_t i=0;i<m.trace.events.size();++i) {
            const auto &e=m.trace.events[i];
            if(isCommand(e,ScanAbort)){abortAt=i+1;check(e.bytes.size()==8 && u32(e.bytes.data())==uid && !u32(e.bytes.data()+4),"SCAN_ABORT_UMAC names the running UID");}
            if(e.kind=="management-queue" && !frameAt)frameAt=i+1;
            if(e.kind=="stop" && !stopAt)stopAt=i+1;
        }
        check(abortAt && frameAt && stopAt && abortAt<frameAt && frameAt<stopAt,"scan abort, then deauthentication frame, then stop");
        check(!m.enabled && !m.scanning && !m.scanTicks && !m.externalSecurity.open && !m.keys.materialPresent &&
              m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1 &&
              m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_STATE && m.pendingFault==Error::None,
              "disconnect completes as one explicit reset with no fault, whatever the abort outcome");
        check(completed==(status==0),"only an accepted abort waits for SCAN_COMPLETE");
        check(m.scanDisconnectAborts==(status==0?1U:0U) && m.scanUnreported==(status==0?0U:1U),
              "a completion processed before the teardown counts as an abort reported first; none counts as unreported");
    }
}
// W1: the production members program a negotiated VHT80 link. Expected
// payloads are independent literals: PHY (mld/phy.c:136-176), LINK
// (link.c:172-246, mac-cfg.h offsets: protection 52, qos_flags 56, ac[] 60),
// STA (sta.c:510-552; mimo 40, spacing 56, size 60, sp_length 64) and TLC v6
// (rs.h; width 8, mode 9, chains 10, sgi 11, flags 12, non-HT 14, ht_rates 16/28,
// max_mpdu 40).
static std::vector<uint8_t> tlc(uint8_t width,uint8_t mode,uint8_t chains,uint8_t sgi,uint16_t flags,uint16_t legacy,
                                uint32_t nss1,uint32_t nss2,uint16_t mpdu) {
    std::vector<uint8_t> p(44);put32(p.data(),1);p[8]=width;p[9]=mode;p[10]=chains;p[11]=sgi;put16(p.data()+12,flags);
    put16(p.data()+14,legacy);put32(p.data()+16,nss1);put32(p.data()+28,nss2);put16(p.data()+40,mpdu);return p;
}
static void htNegotiation() {
    Fixture f(true);auto &m=f.m;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.sku=0xf;
    const auto own=ht::own(3,3,0xf);
    ht::Permission table[197];
    const unsigned block[4]={36,40,44,48};
    for(unsigned i=0;i<4;++i)table[block[i]]=ht::permission(block[i],14+i,0x60f,true,ht::RegulatoryAllow80);
    std::vector<uint8_t> beacon;vhtBeacon(beacon,0);
    m.negotiation.select(own,{beacon.data(),beacon.size()},36,table);
    check(m.negotiation.chandef.mode==ht::Mode::Vht && m.negotiation.chandef.width==80,"scanned VHT80 BSS selected");
    check(m.authenticate()==Error::None,"VHT80 authentication");
    const auto &e=m.trace.events;
    // PHY: control channel 36, MODE80, ctrl_pos (36 is 30 MHz below 42) 1, secondary 1^4.
    auto phy=linuxPhy(1,36);phy[13]=2;phy[14]=1;phy[28]=5;
    check(isCommand(e[0],PhyContext) && e[0].bytes==phy,"PHY_CONTEXT at the negotiated 80 MHz chandef");
    auto bind=linuxLinkModify({2,0,0,15,0x95,0,0,100,0});put32(bind.data()+56,2);
    auto activate=linuxLinkModify({1,0,1,15,0x95,0,0,100,0});put32(activate.data()+56,2);
    check(e[1].bytes==bind && e[2].bytes==activate,"bind/activate carry MAC_QOS_FLG_TGN on an HT chandef");
    // Before association: NON_HT TLC with the BSS rates (6/12/24/54 -> 0x950), both chains, 20 MHz.
    check(isCommand(e[4],RateConfiguration) && e[4].bytes==tlc(0,0,3,0,0,0x950,0,0,3839),"pre-association TLC is NON_HT");
    // Association response without VHT elements: recovered from the beacon;
    // HT protection mode 1 (non-member).
    std::vector<uint8_t> response;vhtBeacon(response,1);response.erase(response.begin()+52,response.begin()+73);
    m.negotiation.associate(own,{response.data(),response.size()});
    check(m.negotiation.peer.vht && m.negotiation.peer.wme && m.negotiation.qos.protection==6,"association negotiated VHT with QoS");
    m.trace.events.clear();check(m.associate()==Error::None,"VHT80 association");
    expectKinds(m.trace,{"command","command","command","command","command"});
    const auto &a=m.trace.events;
    check(isCommand(a[0],StationConfiguration) && u32(a[0].bytes.data()+40)==1 && u32(a[0].bytes.data()+44)==0 &&
          u32(a[0].bytes.data()+56)==6 && u32(a[0].bytes.data()+60)==7 && u32(a[0].bytes.data()+64)==128 && u32(a[0].bytes.data()+68)==0,
          "STA_CONFIG: MIMO, A-MPDU spacing 8 us (6), VHT exponent 7, WMM SP 128");
    check(isCommand(a[1],RateConfiguration) && a[1].bytes==tlc(0,2,3,7,3,0x950,0x3ff,0x3ff,11454),
          "associated VHT TLC: 20 MHz until authorized, MCS0-9 x2, SGI 20/40/80, STBC|LDPC");
    auto associated=linuxLinkModify({0x5e,0,1,15,0x95,0,1,100,200});
    put32(associated.data()+52,6);put32(associated.data()+56,3);
    const uint16_t ac[4][5]={{15,1023,7,1,0},{15,1023,3,2,0},{7,15,2,4,94*32},{3,7,2,8,47*32}};
    for(unsigned i=0;i<4;++i){auto *q=associated.data()+60+i*8;put16(q,ac[i][0]);put16(q+2,ac[i][1]);q[4]=static_cast<uint8_t>(ac[i][2]);
        q[5]=static_cast<uint8_t>(ac[i][3]);put16(q+6,ac[i][4]);}
    check(isCommand(a[3],LinkConfiguration) && a[3].bytes==associated,"associated LINK: WMM EDCA, UPDATE_EDCA|TGN, HT|FAT protection");
    // ASSOC -> AUTHORIZED: one TLC at the full 80 MHz (mac80211.c:1924-1927).
    check(m.supplicantChannel.bind(&m),"owner lease");m.externalAssociation.connected=true;
    m.externalSecurity.associate(f.node.ni_bssid,false);
    m.trace.events.clear();BSSupplicantPort port={};port.authorized=1;
    check(m.portSupplicant(port)==Error::None && m.authorized(),"port authorized");
    check(m.trace.events.size()==1 && isCommand(m.trace.events[0],RateConfiguration) &&
          m.trace.events[0].bytes==tlc(2,2,3,7,3,0x950,0x3ff,0x3ff,11454),"authorized TLC uses 80 MHz");
    m.trace.events.clear();check(m.portSupplicant(port)==Error::None && m.trace.events.empty(),"no repeated TLC while authorized");
    // Teardown: a firmware restart ends every BAID; disable forgets the association.
    check(m.blockAck.reorder.start(0,3,10,64,0,1),"RX BA session");
    check(m.restartRuntime()==Error::None && !m.blockAck.reorder.active(),"firmware restart clears host BA state");
    check(m.blockAck.reorder.start(5,4,10,64,0,1),"another RX BA session");m.blockAck.txPending=true;
    m.disable();
    check(!m.negotiation.selected && !m.negotiation.associated && !m.blockAck.reorder.active() && !m.blockAck.txPending &&
          ht::sameChandef(m.negotiation.phy(36),ht::legacy(36)),"disable releases negotiation and BA state");
}
// #669 a VHT160 association through the production members: our 160 MHz
// capability from the NVM channel map, PHY_CONTEXT MODE160 with the control
// position of channel 36 in the 36-64 block, and the authorized TLC at
// IWL_TLC_MNG_CH_WIDTH_160MHZ with SGI 160 and the 160 MHz rate column.
static void vht160Negotiation() {
    Fixture f(true);auto &m=f.m;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.sku=0xf;m.nvm.count=51;
    for(unsigned i=14;i<22;++i)m.nvm.channels[i]=0xe0f;
    check(ht::vht160Supported(m.nvm.channels,m.nvm.count,m.nvm.sku),"NVM map grants VHT 160");
    const auto own=ht::own(3,3,0xf,true);
    ht::Permission table[197];
    const unsigned block[8]={36,40,44,48,52,56,60,64};
    for(unsigned i=0;i<8;++i)table[block[i]]=ht::permission(block[i],14+i,0xe0f,true,ht::RegulatoryAllow80|ht::RegulatoryAllow160);
    std::vector<uint8_t> beacon;vhtBeacon(beacon,0);
    put32(beacon.data()+52+2,0x0f8b69f6);beacon[52+14+4]=50; // VHT cap: 160 MHz, SGI 160; VHT op CCFS1 50
    m.negotiation.select(own,{beacon.data(),beacon.size()},36,table);
    check(m.negotiation.chandef.mode==ht::Mode::Vht && m.negotiation.chandef.width==160 && m.negotiation.chandef.center==50,"scanned VHT160 BSS selected");
    check(m.authenticate()==Error::None,"VHT160 authentication");
    auto phy=linuxPhy(1,36);phy[13]=3;phy[14]=3;phy[28]=7;
    check(isCommand(m.trace.events[0],PhyContext) && m.trace.events[0].bytes==phy,"PHY_CONTEXT MODE160, ctrl_pos 3");
    m.negotiation.associate(own,{beacon.data(),beacon.size()});
    check(m.negotiation.peer.bandwidth==160,"160 MHz link station");
    m.trace.events.clear();check(m.associate()==Error::None,"VHT160 association");
    check(m.supplicantChannel.bind(&m),"owner lease");m.externalAssociation.connected=true;
    m.externalSecurity.associate(f.node.ni_bssid,false);
    m.trace.events.clear();BSSupplicantPort port={};port.authorized=1;
    check(m.portSupplicant(port)==Error::None && m.authorized(),"port authorized");
    auto expected=tlc(3,2,3,15,3,0x950,0x3ff,0x3ff,11454);put32(expected.data()+20,0x3ff);put32(expected.data()+32,0x3ff);
    check(m.trace.events.size()==1 && isCommand(m.trace.events[0],RateConfiguration) && m.trace.events[0].bytes==expected,
          "authorized TLC: 160 MHz, SGI 20/40/80/160, MCS 0-9 x2 in the 80 and 160 columns");
    m.disable();
}
// #671 EHT association through the production members: an EHT AP on VHT80
// (HE 40/80 and 160 with 160 maps) whose EHT Operation widens the link to
// 160 MHz with channel 64 punctured; EHT capabilities with A-MPDU exponent
// extension 1, extra EHT LTF and 2 streams at <=80 and 160 MHz.
static void ehtBeaconElements(std::vector<uint8_t> &v) {
    const uint8_t cap[]={255,26,35, 0x01,0x00,0x80,0x10,0x00,0x00, 0x0c,0x20,0x08,0,0,0,0,0,0,0x80,0,
        0xfa,0xff,0xfa,0xff, 0xfa,0xff,0xfa,0xff};
    const uint8_t op[]={255,7,36, 0xf4,0x3f,0x00,0x15, 0xfc,0xff};
    const uint8_t eht[]={255,18,108, 0x00,0x01, 0,0,0,0,0,0x40,0,0,0, 0x22,0x22,0x22, 0x22,0x22,0x22};
    const uint8_t ehtOp[]={255,11,106, 0x03, 0x11,0x11,0x11,0x11, 3,42,50, 0x80,0x00};
    v.insert(v.end(),cap,cap+sizeof(cap));v.insert(v.end(),op,op+sizeof(op));
    v.insert(v.end(),eht,eht+sizeof(eht));v.insert(v.end(),ehtOp,ehtOp+sizeof(ehtOp));
}
static void ehtNegotiation() {
    Fixture f(true);auto &m=f.m;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.sku=0x1f;m.nvm.count=51;
    for(unsigned i=14;i<22;++i)m.nvm.channels[i]=0xe0f;
    const auto own=m.ownCapabilities();check(own.eht && own.he,"11ax SKU: HE and EHT");
    ht::Permission table[197];const unsigned block[8]={36,40,44,48,52,56,60,64};
    for(unsigned i=0;i<8;++i)table[block[i]]=ht::permission(block[i],14+i,0xe0f,true,ht::RegulatoryAllow80|ht::RegulatoryAllow160);
    std::vector<uint8_t> beacon;vhtBeacon(beacon,0);put32(beacon.data()+52+2,0x0f8b69f6);ehtBeaconElements(beacon);
    m.negotiation.select(own,{beacon.data(),beacon.size()},36,table);
    const auto &c=m.negotiation.chandef;
    check(c.eht && c.he && c.width==160 && c.center==50 && c.punctured==0x80,"EHT160 with channel 64 punctured selected");
    check(m.negotiation.request.ehtBytes().size==20,"EHT Capabilities element at the 160 MHz limit");
    check(m.authenticate()==Error::None,"EHT authentication");
    auto phy=linuxPhy(1,36);phy[13]=3;phy[14]=3;phy[28]=7;put16(phy.data()+22,0x80);
    check(isCommand(m.trace.events[0],PhyContext) && m.trace.events[0].bytes==phy,"PHY_CONTEXT MODE160 with puncture_mask 0x80");
    std::vector<uint8_t> response;vhtBeacon(response,1);response.erase(response.begin()+52,response.begin()+73);ehtBeaconElements(response);
    m.negotiation.associate(own,{response.data(),response.size()});
    check(m.negotiation.peer.eht && m.negotiation.peer.bandwidth==160,"EHT link station");
    m.trace.events.clear();check(m.associate()==Error::None,"EHT association");
    const auto &a=m.trace.events;
    check(a.size()==5 && isCommand(a[2],MacConfiguration) && a[2].bytes[24]==1 && a[2].bytes[26]==1,"MAC_CONFIG he_support and eht_support");
    check(isCommand(a[1],RateConfiguration) && a[1].bytes[8]==0 && a[1].bytes[9]==4 && (a[1].bytes[12]&0x40) &&
          a[1].bytes[16]==0xff && a[1].bytes[17]==0x3f && !a[1].bytes[20],"TLC EHT mode, extra LTF, <=80 column before authorization");
    check(isCommand(a[0],StationConfiguration) && a[0].bytes[60]==9,"STA_CONFIG A-MPDU exponent 7+2+1 capped at 9");
    check(isCommand(a[3],LinkConfiguration) && a[3].bytes[24]==0x7e,"LINK_CONFIG HE parameters for the EHT link");
    check(m.supplicantChannel.bind(&m),"owner lease");m.externalAssociation.connected=true;
    m.externalSecurity.associate(f.node.ni_bssid,false);
    m.trace.events.clear();BSSupplicantPort port={};port.authorized=1;
    check(m.portSupplicant(port)==Error::None && m.authorized(),"port authorized");
    const auto &t=m.trace.events;
    check(t.size()==1 && t[0].bytes[8]==3 && t[0].bytes[20]==0xff && t[0].bytes[21]==0x3f && t[0].bytes[32]==0xff && t[0].bytes[33]==0x3f &&
          !t[0].bytes[24],"authorized TLC at 160 MHz: EHT MCS 0-13 x2 in the 80 and 160 columns, no 320 column");
    m.disable();
}
// #670 HE association through the production members: an HE AP on VHT80
// (HE Capabilities: HTC-HE, ACK-enabled, A-MPDU exponent extension 2; PHY
// 40/80, LDPC, STBC RX, nominal padding 16 us; HE Operation: PE 4, RTS
// threshold 1023, BSS color 0x15; MU EDCA) and the three VHT fallbacks.
static void heElements(std::vector<uint8_t> &v) {
    const uint8_t cap[]={255,22,35, 0x01,0x00,0x80,0x10,0x00,0x00, 0x04,0x20,0x08,0,0,0,0,0,0,0x80,0, 0xfa,0xff,0xfa,0xff};
    const uint8_t op[]={255,7,36, 0xf4,0x3f,0x00,0x15, 0xfc,0xff};
    const uint8_t edca[]={255,14,38,0x01, 0x08,0xa4,0x30, 0x27,0xa4,0x31, 0x42,0x43,0x32, 0x62,0x32,0x33};
    v.insert(v.end(),cap,cap+sizeof(cap));v.insert(v.end(),op,op+sizeof(op));v.insert(v.end(),edca,edca+sizeof(edca));
}
struct AssociationRun {std::vector<Event> auth,assoc,authorized;bool he=false;size_t heElement=0;};
static AssociationRun associationRun(uint32_t sku,bool heBeacon,bool heResponse,bool no11ax=false,size_t failAt=0) {
    AssociationRun run;Fixture f(true);auto &m=f.m;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.sku=sku;
    const auto own=ht::own(3,3,sku);ht::Permission table[197];
    const unsigned block[4]={36,40,44,48};
    for(unsigned i=0;i<4;++i)table[block[i]]=ht::permission(block[i],14+i,0x60f,true,ht::RegulatoryAllow80);
    std::vector<uint8_t> beacon;vhtBeacon(beacon,0);if(heBeacon)heElements(beacon);
    m.negotiation.select(own,{beacon.data(),beacon.size()},36,table,no11ax);run.heElement=m.negotiation.request.heBytes().size;
    check(m.authenticate()==Error::None,"authentication");run.auth=m.trace.events;
    std::vector<uint8_t> response;vhtBeacon(response,1);response.erase(response.begin()+52,response.begin()+73);
    if(heResponse)heElements(response);
    m.negotiation.associate(own,{response.data(),response.size()});run.he=m.negotiation.peer.he;
    m.trace.events.clear();m.trace.failAt=failAt;
    if(failAt) {
        check(m.associate()==Error::Firmware && m.trace.events.size()==failAt,"a refused HE association command stops the sequence");
        return run;
    }
    check(m.associate()==Error::None,"association");run.assoc=m.trace.events;
    check(m.supplicantChannel.bind(&m),"owner lease");m.externalAssociation.connected=true;
    m.externalSecurity.associate(f.node.ni_bssid,false);
    m.trace.events.clear();BSSupplicantPort port={};port.authorized=1;
    check(m.portSupplicant(port)==Error::None && m.authorized(),"port authorized");run.authorized=m.trace.events;
    return run;
}
static bool sameEvents(const std::vector<Event> &a,const std::vector<Event> &b) {
    if(a.size()!=b.size())return false;
    for(size_t i=0;i<a.size();++i)if(a[i].kind!=b[i].kind || a[i].bytes!=b[i].bytes || !(a[i].id.group==b[i].id.group && a[i].id.opcode==b[i].id.opcode))return false;
    return true;
}
static void heNegotiation() {
    const auto vht=associationRun(0x0f,false,false);
    const auto he=associationRun(0x1f,true,true);
    check(he.he && he.heElement==28,"HE AP: HE Capabilities element requested and HE negotiated");
    check(sameEvents(he.auth,vht.auth),"PHY, LINK bind/activate, pre-association STA_CONFIG and TLC are the VHT80 ones");
    check(he.assoc.size()==vht.assoc.size() && he.assoc.size()==5 && sameEvents({he.assoc[4]},{vht.assoc[4]}),"same five association commands");
    // STA_CONFIG: ack_enabled, A-MPDU exponent 7 + 2 = 9, PPE from nominal
    // padding 16 us {none, BPSK}, HTC flags HTC-HE.
    auto sta=vht.assoc[0].bytes;put32(sta.data()+48,1);put32(sta.data()+60,9);
    for(unsigned i=0;i<20;i+=2){sta[72+i]=7;sta[73+i]=0;}
    put32(sta.data()+92,1);
    check(isCommand(he.assoc[0],StationConfiguration) && he.assoc[0].bytes==sta,"HE STA_CONFIG fields");
    // TLC: HE mode, MCS 0-11 for 2 streams, 160 column 0xff from the zeroed map, no SGI, STBC|LDPC.
    auto rates=tlc(0,3,3,0,3,0x950,0xfff,0xfff,11454);put32(rates.data()+20,0xff);put32(rates.data()+32,0xff);
    check(isCommand(he.assoc[1],RateConfiguration) && he.assoc[1].bytes==rates,"HE TLC_MNG_CONFIG");
    auto mac=vht.assoc[2].bytes;mac[24]=1;
    check(isCommand(he.assoc[2],MacConfiguration) && he.assoc[2].bytes==mac,"MAC_CONFIG he_support once associated");
    // LINK: mask 0x7e, PE duration 4, MU EDCA at fw AC BK,BE,VI,VO, RTS
    // threshold 1023, LINK_FLG_MU_EDCA_CW, BSS color 0x15.
    auto link=vht.assoc[3].bytes;put32(link.data()+24,0x7e);link[100]=4;
    const uint16_t backoff[4][4]={{4,10,7,0x31},{4,10,8,0x30},{3,4,2,0x32},{2,3,2,0x33}};
    for(unsigned a=0;a<4;++a)for(unsigned i=0;i<4;++i)put16(link.data()+104+a*8+i*2,backoff[a][i]);
    put16(link.data()+146,0x3ff);put32(link.data()+148,2);link[165]=0x15;
    check(isCommand(he.assoc[3],LinkConfiguration) && he.assoc[3].bytes==link,"LINK_CONFIG HE parameters");
    auto authorized=rates;authorized[8]=2;
    check(he.authorized.size()==1 && he.authorized[0].bytes==authorized,"authorized HE TLC at 80 MHz");
    // Fallbacks: each run is the VHT run command for command.
    const AssociationRun fallbacks[3]={associationRun(0x1f,false,false),associationRun(0x1f,true,false),associationRun(0x1f,true,true,true)};
    const char *names[3]={"VHT-only AP with the 11ax SKU: the VHT link","HE AP answering without HE: the VHT link",
        "Mcc11axDisabled: the VHT link and no HE element"};
    for(unsigned i=0;i<3;++i)
        check(!fallbacks[i].he && sameEvents(fallbacks[i].auth,vht.auth) && sameEvents(fallbacks[i].assoc,vht.assoc) &&
              sameEvents(fallbacks[i].authorized,vht.authorized) && (i==1 || !fallbacks[i].heElement),names[i]);
    // Firmware refusing any HE association command ends the attempt there.
    for(size_t failure=1;failure<=5;++failure)associationRun(0x1f,true,true,false,failure);
}
// The applied MCC widths, the key-change reorder release and the watchdog
// link service are wired into the exact production members.
static void linkHooks() {
    Fixture f;connected(f);auto &m=f.m;
    check(m.regulatoryWidths.valid && m.regulatoryWidths.flags[0]==9 && !m.regulatoryWidths.flags[1],"applied MCC channel flags kept");
    check(ItlMld::beforeSupplicantKey(&m)==Error::None && m.reorderReleases==1 && m.keyFence.pending(),
          "a key change releases held frames before the RX fence");
    Fixture w;connected(w);const auto before=w.m.linkServices;ItlMld::watchdogAction(&w.m,nullptr);
    check(w.m.linkServices==before+1,"watchdog services BA timers and rate properties");
}
// kit101: QoS Data from a WMM AP through the exact production RX members.
// Descriptors are built byte by byte (fw/api/rx.h offsets); RxFrame.hpp
// normalizes them as Linux iwl_mld_build_rx_skb does.
static std::vector<uint8_t> rxPacket(const Fixture &f,const ItlMld &m,uint8_t fc1,uint16_t seq,int tid,uint64_t pn,bool pad,
                                     const std::vector<uint8_t> &body,uint32_t status) {
    std::vector<uint8_t> mpdu(24,0);mpdu[0]=tid>=0?0x88:0x08;mpdu[1]=fc1;
    std::memcpy(mpdu.data()+4,m.radio.ic_myaddr,6);std::memcpy(mpdu.data()+10,f.node.ni_bssid,6);
    const uint8_t source[6]={2,0x99,0x88,0x77,0x66,0x55};std::memcpy(mpdu.data()+16,source,6);put16(mpdu.data()+22,static_cast<uint16_t>(seq<<4));
    if(tid>=0){mpdu.push_back(static_cast<uint8_t>(tid));mpdu.push_back(0);}
    if(fc1&0x40){const uint8_t iv[8]={static_cast<uint8_t>(pn),static_cast<uint8_t>(pn>>8),0,0x20,0,0,0,0};mpdu.insert(mpdu.end(),iv,iv+8);}
    if(pad){mpdu.push_back(0xee);mpdu.push_back(0xee);}
    mpdu.insert(mpdu.end(),body.begin(),body.end());
    std::vector<uint8_t> d(64,0);put16(d.data(),static_cast<uint16_t>(mpdu.size()));d[3]=pad?0x20:0;put32(d.data()+12,status);
    put32(d.data()+36,0x0103);d.insert(d.end(),mpdu.begin(),mpdu.end());return d;
}
static bool deliver(ItlMld &m,const std::vector<uint8_t> &packet) {
    RxMpdu mpdu;uint8_t out[4096];
    if(rxMpdu({packet.data(),packet.size()},out,sizeof(out),mpdu)!=RxLayout::Ok)return false;
    m.receiveData(out,mpdu.length,mpdu.status,mpdu.reorder,mpdu.amsduInfo,mpdu.macFlags2,mpdu.rate);return true;
}
static void qosDataDelivery() {
    Fixture f;auto &m=f.m;connected(f);
    std::memcpy(m.externalAssociation.value.bssid,f.node.ni_bssid,6);m.externalAssociation.value.frequency=2412;
    HostIface iface;HostNetStat stats;m.radio.ic_if.iface=&iface;m.radio.ic_if.netStat=&stats;iface.driverInput=&stats.inputPackets;
    const std::vector<uint8_t> ip={0xaa,0xaa,3,0,0,0,8,0,0x45,0,0,0x1c,0,0,0x40,0};
    // Padded CCMP QoS Data TID 0 (header | IV | pad | body) reaches the interface.
    check(deliver(m,rxPacket(f,m,0x42,1,0,1,true,ip,0x243)) && iface.input.size()==1 && iface.input[0].size()==22 &&
          !std::memcmp(iface.input[0].data(),m.radio.ic_myaddr,6) && iface.input[0][14]==0x45 && m.rxStats.delivered==1 &&
          stats.inputPackets==1 && m.negotiation.rxRate==0x0103 && iface.queuedInputs==1 && iface.flushes==1 &&
          iface.countAtFlush==std::vector<unsigned>({1}) && iface.stackPackets==1 && iface.stackBytes==22,
          "padded CCMP QoS Data delivered (queued then flushed; ifnet Ipkts/Ibytes credited once)");
    // Unpadded, TID 5, next PN.
    check(deliver(m,rxPacket(f,m,0x42,2,5,2,false,ip,0x243)) && iface.input.size()==2,"unpadded QoS Data, TID 5");
    // Non-QoS (kit097 shape) still works.
    check(deliver(m,rxPacket(f,m,0x42,3,-1,3,false,ip,0x243)) && iface.input.size()==3,"non-QoS Data");
    // A retry of the same sequence is a duplicate (iwl_mld_is_dup).
    check(deliver(m,rxPacket(f,m,0x4a,3,-1,4,false,ip,0x243)) && iface.input.size()==3 && m.rxStats.drops[RxDropDuplicate]==1,
          "retried duplicate counted");
    // A PN replay is counted as a data crypto drop.
    check(deliver(m,rxPacket(f,m,0x42,4,0,1,true,ip,0x243)) && iface.input.size()==3 &&
          m.rxStats.drops[RxDropData+static_cast<unsigned>(SupplicantData::Drop::Crypto)]==1,"PN replay counted");
    // Another transmitter.
    auto foreign=rxPacket(f,m,0x42,5,0,5,true,ip,0x243);foreign[64+15]^=1;
    check(deliver(m,foreign) && iface.input.size()==3 && m.rxStats.drops[RxDropForeign]==1,"foreign transmitter counted");
    // Unprotected QoS EAPOL (TID 7) with the pad directly after the header.
    std::vector<uint8_t> eapol={0xaa,0xaa,3,0,0,0,0x88,0x8e,2,3,0,0x5f};eapol.resize(8+99,0);
    const auto queued=m.supplicantChannel.queued();
    check(deliver(m,rxPacket(f,m,0x02,6,7,0,true,eapol,0x003)) && m.rxStats.eapol==1 && m.supplicantChannel.queued()==queued+1 &&
          m.supplicantChannel.front() && iface.input.size()==3,"padded QoS EAPOL reaches the supplicant, not the stack");
    // EAPOL into a queue the owner stopped draining: counted, no runtime fault.
    uint64_t faultBefore=0;const bool hadFault=lastProperty(m.owner,"LastRuntimeFault",faultBefore);
    while(m.supplicantChannel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0)){}
    check(deliver(m,rxPacket(f,m,0x02,8,7,0,true,eapol,0x003)) && m.rxStats.drops[RxDropEapolQueue]==1 &&
          m.supplicantChannel.dropped(BS_SUPPLICANT_EVENT_EAPOL_RX)==1 && m.enabled && !m.lossPending,
          "EAPOL refused by a full queue is counted without a fault");
    uint64_t faultAfter=0;check(lastProperty(m.owner,"LastRuntimeFault",faultAfter)==hadFault && faultAfter==faultBefore,"no LastRuntimeFault");
    while(m.supplicantChannel.queued())m.supplicantChannel.pop();
    // Without an association nothing is delivered.
    m.externalAssociation.connected=false;
    check(deliver(m,rxPacket(f,m,0x42,7,0,9,true,ip,0x243)) && iface.input.size()==3 && m.rxStats.drops[RxDropNotReady]==1,
          "not associated counted");
    check(!std::strcmp(RxCounters::name(RxDropData+static_cast<unsigned>(SupplicantData::Drop::Crypto)),"RxDropDataCrypto") &&
          !std::strcmp(RxCounters::name(RxDropForeign),"RxDropForeign"),"counter names align with SupplicantData::Drop");
    m.radio.ic_if.iface=nullptr;m.radio.ic_if.netStat=nullptr;
}
// #92 roam without a firmware restart. The firmware double is a model of the
// station and key tables the port's commands build (STA_CONFIG adds, STA_REMOVE
// removes; SEC_KEY action 1 adds, 3 removes).
template<class T> static T payload(const Event &e) {T value={};check(e.bytes.size()==sizeof(T),"command payload size");std::memcpy(&value,e.bytes.data(),sizeof(T));return value;}
struct FirmwareTables {
    std::vector<std::vector<uint8_t>> stations;std::vector<std::pair<uint32_t,uint32_t>> keys; // (id, flags&group)
    void apply(const Trace &trace) {
        for(const auto &e:trace.events) {
            if(isCommand(e,StationConfiguration)) {
                const auto s=payload<wire::StationConfiguration>(e);check(s.id==0,"station id 0");
                stations.assign(1,std::vector<uint8_t>(s.linkAddress,s.linkAddress+6));
            } else if(isCommand(e,StationRemove)) {
                check(payload<wire::StationRemove>(e).id==0 && stations.size()==1,"STA_REMOVE names the station in firmware");
                stations.clear();
            } else if(isCommand(e,SecurityKey)) {
                const auto k=payload<wire::SecurityKey>(e);const std::pair<uint32_t,uint32_t> key={k.id,k.flags&0x48};
                if(k.action==1)keys.push_back(key);
                else {auto at=std::find(keys.begin(),keys.end(),key);check(k.action==3 && at!=keys.end(),"SEC_KEY remove names an installed key");keys.erase(at);}
            }
        }
    }
};
static void roamFixture(Fixture &f) {
    auto &m=f.m;connected(f);m.phy=true;std::memcpy(m.externalAssociation.value.bssid,f.node.ni_bssid,6);
    // The left BSS also has an IGTK and an RX block-ack session.
    const uint8_t igtk[16]={4};auto accepted=[](void *,const wire::SecurityKey &){return Error::None;};
    check(m.integrityKeys.install(4,igtk,16,0,nullptr,accepted)==Error::None &&
          m.blockAck.reorder.start(0,3,0,64,0,100),"roam fixture: IGTK and BA session");
    m.trace.events.clear();
}
static BSSupplicantDeauthenticate roamRequest(const Fixture &f) {
    BSSupplicantDeauthenticate roam={};roam.reason=1;roam.flags=BS_SUPPLICANT_DEAUTH_ROAM;std::memcpy(roam.peer,f.node.ni_bssid,6);return roam;
}
// A target heard only during a connected scan crosses the actual ROAM and
// AUTHENTICATE paths. Radio and node allocation stand in for the device/OS.
static void connectedScanSelection() {
    Fixture f;auto &m=f.m;roamFixture(f);
    const uint8_t target[]={2,1,2,3,4,5},name[]={'A','P','1'};
    m.externalAssociation.value.ssidLength=3;std::memcpy(m.externalAssociation.value.ssid,name,3);
    m.scanning=true;m.roamCandidates.beginScan();
    uint8_t desc[48]={};desc[7]=64;desc[42]=1;desc[40]=40;
    auto &frame=m.txScratch;frame[0]=0x50;
    std::memcpy(frame+4,m.radio.ic_myaddr,6);std::memcpy(frame+10,target,6);std::memcpy(frame+16,target,6);
    const uint8_t ies[]={0,3,'A','P','1',1,2,0x82,0x84,3,1,1};
    std::memcpy(frame+36,ies,sizeof(ies));const unsigned length=36+sizeof(ies);
    std::memset(frame+4,255,6);m.reportScanFrame({desc,sizeof(desc)},length);
    check(!m.supplicantChannel.queued(),"broadcast probe ignored in a regular legacy-band scan");
    std::memcpy(frame+4,m.radio.ic_myaddr,6);
    m.reportScanFrame({desc,sizeof(desc)},length);
    check(m.supplicantChannel.front() && m.supplicantChannel.front()->frequency==2412,"directed target reported");
    m.supplicantChannel.pop();
    m.radio.ic_channels[2].ic_flags=1;m.radio.ic_channels[2].ic_freq=2417;
    desc[42]=2;desc[40]=80;m.reportScanFrame({desc,sizeof(desc)},length);
    check(m.supplicantChannel.front() && m.supplicantChannel.front()->frequency==2412 &&
          m.supplicantChannel.front()->signalDbm==-40,"adjacent copy reports canonical channel and signal");
    m.supplicantChannel.pop();
    BSSupplicantRoam roam={};roam.leave=roamRequest(f);roam.frequency=2412;roam.ssidLength=3;
    std::memcpy(roam.ssid,name,3);std::memcpy(roam.bssid,target,6);
    const auto generation=m.supplicantChannel.generation();
    frame[0]=0x80;std::memset(frame+4,255,6);
    frame[length]=37;frame[length+1]=3;frame[length+2]=0;frame[length+3]=6;frame[length+4]=1;
    m.reportScanFrame({desc,sizeof(desc)},length+5);m.supplicantChannel.pop();m.scanning=false;
    check(m.roamSupplicant(roam)==Error::NoCandidate && m.authorized() && m.supplicantChannel.generation()==generation,
          "beacon CSA blocks roam before old station teardown");
    m.scanning=true;m.reportScanFrame({desc,sizeof(desc)},length);m.supplicantChannel.pop();m.scanning=false;
    hostClockMs+=30001;
    check(m.roamSupplicant(roam)==Error::NoCandidate && m.authorized(),"expired observation keeps old port open");
    m.scanning=true;m.roamCandidates.beginScan();
    // The named probe was stale. A fresh directed response restores it.
    frame[0]=0x50;std::memcpy(frame+4,m.radio.ic_myaddr,6);
    m.reportScanFrame({desc,sizeof(desc)},length);m.supplicantChannel.pop();m.scanning=false;
    check(m.roamSupplicant(roam)==Error::None && !m.authorized() && !m.keys.active(0,false) &&
          !m.keys.active(1,true) && m.supplicantChannel.generation()==generation+1,"checked roam revokes old port and keys");
    BSSupplicantAuth req={};req.cookie=1;req.frequency=2412;req.ssidLength=3;req.length=30;
    std::memcpy(req.bssid,target,6);std::memcpy(req.ssid,name,3);req.frame[0]=0xb0;req.frame[26]=1;
    std::memcpy(req.frame+4,target,6);std::memcpy(req.frame+10,m.radio.ic_myaddr,6);std::memcpy(req.frame+16,target,6);
    std::memcpy(m.radio.candidate.ni_bssid,target,6);std::memcpy(m.radio.candidate.ni_essid,"old",3);
    failIeSave=true;
    check(m.authenticateSupplicant(req)==Error::NoCandidate && !m.station && !m.externalAuth.selected(),"IE allocation refusal before auth");
    failIeSave=false;failIeCopy=true;
    check(m.authenticateSupplicant(req)==Error::NoCandidate && !m.roamReplays && !m.externalAuth.selected(),"node copy allocation refusal before auth");
    failIeCopy=false;
    check(m.authenticateSupplicant(req)==Error::None && m.station && !m.authorized() && m.roamReplays==1 &&
          !std::memcmp(f.node.ni_essid,name,3) && !std::memcmp(f.node.ni_bssid,target,6) &&
          f.node.ni_rsnie_tlv_len==sizeof(ies) && !std::memcmp(f.node.ni_rsnie_tlv,ies,sizeof(ies)),
          "authentication retries with selected SSID and exact IEs in the closed replacement port");
}
// Feed a beacon and its directed response through the command-gate RX path.
// The partner's profile crosses both Fragment and STA Profile Fragment IEs.
static void multiLinkDiscovery() {
    Fixture f;auto &m=f.m;connected(f);
    m.radio.ic_channels[36].ic_flags=1;m.radio.ic_channels[36].ic_freq=5180;
    const uint8_t reporter[]={2,1,2,3,4,1},partner[]={2,1,2,3,4,9},mld[]={2,0,0,0,0,0x77};
    using Data=std::vector<uint8_t>;
    auto element=[](Data &into,uint8_t id,const Data &bytes,uint8_t fragment=242) {
        size_t pos=0;
        do {
            const size_t len=std::min<size_t>(255,bytes.size()-pos);
            into.push_back(id);into.push_back(static_cast<uint8_t>(len));
            into.insert(into.end(),bytes.begin()+pos,bytes.begin()+pos+len);
            pos+=len;id=fragment;
        } while(pos<bytes.size());
    };
    const Data common={107,0xf0,1,15,2,0,0,0,0,0x77,2,8,0x45,0x23,0x51,0x02,1,0};
    // RNR contains two TBTT records on one channel. Only AP MLD ID 0
    // belongs to the transmitting MLD; the other uses the same IEEE link ID.
    Data rnr={0x10,16,115,36,
              255,2,1,2,3,4,9,0,0,0,0,2,0,0,0x39,0,
              255,2,8,8,8,8,8,0,0,0,0,2,0,1,0x39,0};
    const Data rsn={1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,8,0xc0,0};
    Data eht(15,0);eht[0]=108;eht[1]=0x12;
    auto receive=[&](const Data &ml,const Data &neighbors,bool probe) {
        Data ies;
        element(ies,0,{'l','a','b'});element(ies,1,{0x82,0x84});
        element(ies,48,rsn);element(ies,255,eht);
        if(!neighbors.empty())element(ies,201,neighbors);
        if(!ml.empty())element(ies,255,ml);
        auto *frame=m.txScratch;std::memset(frame,0,36);
        frame[0]=probe?0x50:0x80;
        if(probe)std::memcpy(frame+4,m.radio.ic_myaddr,6);else std::memset(frame+4,255,6);
        std::memcpy(frame+10,reporter,6);std::memcpy(frame+16,reporter,6);
        put64(frame+24,1000);put16(frame+32,100);put16(frame+34,0x11);
        std::memcpy(frame+36,ies.data(),ies.size());
        uint8_t desc[48]={};desc[7]=64;desc[40]=50;desc[42]=1;
        m.scanning=true;m.reportScanFrame({desc,sizeof(desc)},36+ies.size());
    };
    receive(common,rnr,false);
    const auto *event=m.supplicantChannel.front();
    BSMlScanInfo info={};
    check(m.supplicantChannel.queued()==1 && event && event->flags==(BS_SCAN_ML_REPORTER|(2U<<20)|(1U<<9)) &&
          event->frequency==2412 && !std::memcmp(event->data+16,reporter,6) &&
          BSMlBssInfo(event->data+36,event->length-36,&info) && !std::memcmp(info.address,mld,6) &&
          info.linkId==2 && info.hasEml && info.eml==0x251,"reporting link and RNR-only hint, with optional medium sync delay");
    m.supplicantChannel.pop();
    const uint8_t ssid[]={'l','a','b'};
    check(!m.selectedBss(partner,5180,ssid,3),"a TBTT hint alone cannot be selected");
    // STA Info includes MAC, beacon interval and TSF offset. The complete
    // STA profile replaces EHT and excludes both an ordinary and extended IE.
    Data sta={0xf9,0,17,2,1,2,3,4,9,50,0,3,0,0,0,0,0,0,0,0x11,0};
    Data childEht=eht;childEht[1]=0x34;
    element(sta,221,Data(235,0x31));element(sta,255,childEht);element(sta,255,{56,1,48,1,106});
    Data ml=common;element(ml,0,sta,254);
    receive(ml,rnr,true);
    check(m.supplicantChannel.queued()==2,"a fragmented complete profile produces one affiliated BSS");
    m.supplicantChannel.pop();event=m.supplicantChannel.front();
    check(event && event->flags==(BS_SCAN_ML_PROFILE|(2U<<20)) && event->frequency==5180 &&
          event->signalDbm==-127 && !std::memcmp(event->data+16,partner,6) && u16(event->data+32)==50 &&
          u32(event->data+24)==1003 && BSMlBssInfo(event->data+36,event->length-36,&info) &&
          info.linkId==9 && !std::memcmp(info.address,mld,6) && info.eml==0x251,
          "partner uses RNR frequency, profile BSSID and TSF, reporter MLD and common EML");
    Bytes effective={event->data+36,event->length-36};
    const auto *cap=ProfileElements::find(effective,255,108);
    check(cap && cap[3]==0x34 && !ProfileElements::find(effective,48) && ProfileElements::find(effective,0) &&
          !ProfileElements::find(effective,255,56) && m.selectedBss(partner,5180,ssid,3),
          "selected profile carries overridden EHT, excluded RSN and inherited SSID");
    m.supplicantChannel.pop();
    const Data mldOnly={1,3,115,36,0,0x39,0};
    receive(ml,mldOnly,true);m.supplicantChannel.pop();event=m.supplicantChannel.front();
    check(event && event->frequency==5180 && !std::memcmp(event->data+16,partner,6) &&
          !m.selectedBss(partner,5180,ssid,3),"type 1 MLD params identify a discovery-only nonprimary link");
    m.supplicantChannel.pop();
    sta.resize(21);element(sta,255,{56,0,1,108});
    ml=common;element(ml,0,sta);receive(ml,rnr,false);
    m.supplicantChannel.pop();event=m.supplicantChannel.front();
    check(event && ProfileElements::find({event->data+36,event->length-36},48) &&
          !ProfileElements::find({event->data+36,event->length-36},255,108),
          "extension non-inheritance excludes EHT while RSN inherits");
    const auto *selected=m.selectedBss(partner,5180,ssid,3);
    check(selected && selected->length==event->length && !std::memcmp(selected->frame,event->data,event->length),
          "updated beacon profile supplies the same effective RSN/EHT to the SME and selected BSS");
    m.supplicantChannel.pop();
    auto noPartner=[&](const Data &invalid,const Data &neighbors,const char *why) {
        receive(invalid,neighbors,true);check(m.supplicantChannel.queued()==1,why);m.supplicantChannel.pop();
    };
    auto bad=common;bad[3]=255;noPartner(bad,rnr,"truncated common info");
    bad=ml;bad[common.size()+1]++;noPartner(bad,rnr,"subelement extends past Basic MLE");
    bad=ml;bad[common.size()+4]=9;noPartner(bad,rnr,"STA info omits required TSF field");
    bad=ml;bad.back()=108;bad[bad.size()-2]=2;noPartner(bad,rnr,"truncated extended non-inheritance list");
    auto wrong=rnr;wrong[5]^=0x10;noPartner(ml,wrong,"TBTT BSSID disagrees with profile");
    wrong=rnr;wrong.pop_back();noPartner(ml,wrong,"truncated second TBTT record discards RNR");
    wrong=rnr;wrong[19]|=0x20;noPartner(ml,wrong,"disabled link is never materialized");
    receive({}, {},true);event=m.supplicantChannel.front();
    check(event && !event->flags && !BSMlBssInfo(event->data+36,event->length-36,&info),
          "ordinary AP has no ML flags, link ID or MLD address");
    m.supplicantChannel.pop();m.scanning=false;

    BSSupplicantScan request=scanRequest(m);request.frequencyCount=request.ssidCount=1;request.frequencies[0]=2412;
    BSMlProbeTarget target={};std::memcpy(target.bssid,reporter,6);
    const uint8_t preq[]={255,9,107,17,0,2,0,0,2,0x19,0};
    target.length=sizeof(preq);std::memcpy(target.ie,preq,sizeof(preq));
    m.radio.ic_channels[1].ic_flags|=IEEE80211_CHAN_PASSIVE;
    check(m.scanSupplicant(&request,&target)==Error::Invalid && !m.scanning,"no-IR blocks the directed probe");
    m.radio.ic_channels[1].ic_flags&=~IEEE80211_CHAN_PASSIVE;
    check(m.scanSupplicant(&request,&target)==Error::None,"directed probe submitted on reporting frequency");
    const auto &out=m.scanScratch;
    check(out.count==1 && out.channels[0].number==1 && (out.channels[0].flags&1) &&
          out.probe[4]==255 && !std::memcmp(out.probe+16,reporter,6) &&
          out.common.length==sizeof(preq) && !std::memcmp(out.probe+out.common.offset,preq,sizeof(preq)),
          "UMAC v18 has the reporting BSSID, active channel and exact partner ML probe IE");
    receive(ml,rnr,true);
    check(m.mlResponseLinks==(1U<<9),"response readout identifies the affiliate supplied by the directed reply");
}
// Use distinct synthetic reporter and MLD addresses for the directed probe response.
static void directedMlResponse() {
    using Data=std::vector<uint8_t>;
    Fixture f;connected(f);auto &m=f.m;
    m.nvm.count=18;
    for(unsigned ch:{6U,48U}) {
        m.radio.ic_channels[ch].ic_flags=1;
        m.radio.ic_channels[ch].ic_freq=SupplicantScan::frequency(ch);
    }
    const uint8_t reporter[]={0x02,0,0,1,0,1},other[]={0x02,0,0,2,0,1};
    const uint8_t partner[]={2,1,2,3,4,1};
    const uint8_t preq[]={0xff,9,0x6b,0x11,0,2,0,0,2,0x11,0};
    BSMlProbeTarget target={};std::memcpy(target.bssid,reporter,6);
    std::memcpy(target.ie,preq,sizeof(preq));target.length=sizeof(preq);
    auto scan=[&](const BSMlProbeTarget *to) {
        auto request=scanRequest(m);request.ssidCount=1;
        if(to) {
            request.frequencyCount=1;request.frequencies[0]=2437;
            request.ssids[0].length=3;std::memcpy(request.ssids[0].data,"net",3);
        }
        m.scanning=false;
        check(m.scanSupplicant(&request,to)==Error::None,"firmware accepts survey or directed scan");
    };
    const auto ie=[](Data &ies,uint8_t id,const Data &payload) {
        ies.push_back(id);ies.push_back(static_cast<uint8_t>(payload.size()));
        ies.insert(ies.end(),payload.begin(),payload.end());
    };
    const Data basic={107,0xb0,1,13,0x02,0,0,1,0,2,0,8,1,0x40,1,0};
    const Data outsider={107,0xb0,1,13,0x02,0,0,2,0,2,1,8,1,0x40,1,0};
    const Data rnr={0,16,115,48,255,2,1,2,3,4,1,0,0,0,0,2,0,0,1,0};
    // Hostap's complete probe profile includes DTIM after the TSF offset.
    const Data sta={0xf1,1,19,2,1,2,3,4,1,100,0,0,0,0,0,0,0,0,0,0,2,0x11,0};
    auto receive=[&](const uint8_t *bssid,unsigned ch,const Data &ies,bool response,bool ours=true) {
        uint8_t *frame=m.txScratch;std::memset(frame,0,36);
        frame[0]=response?0x50:0x80;
        if(response && ours)std::memcpy(frame+4,m.radio.ic_myaddr,6);else std::memset(frame+4,255,6);
        std::memcpy(frame+10,bssid,6);std::memcpy(frame+16,bssid,6);
        put16(frame+32,100);put16(frame+34,0x11);
        std::memcpy(frame+36,ies.data(),ies.size());
        uint8_t desc[48]={};desc[7]=ch<=14?64:0;desc[42]=ch;desc[40]=50;
        m.reportScanFrame({desc,sizeof(desc)},36+ies.size());
    };
    const Data base={0,3,'n','e','t',1,2,0x82,0x84};
    auto drain=[&] {while(m.supplicantChannel.front())m.supplicantChannel.pop();};
    auto partnerCommon=basic;partnerCommon[10]=1;
    Data beacon=base;ie(beacon,255,partnerCommon);
    scan(nullptr);receive(partner,48,beacon,false);drain();
    scan(nullptr);
    Data survey=base;ie(survey,255,basic);ie(survey,201,rnr);
    receive(reporter,6,survey,false);drain();
    scan(&target);
    const auto &cmd=m.scanScratch;
    check(cmd.count==1 && cmd.channels[0].number==6 && (cmd.channels[0].flags&1) &&
          cmd.ssids[0].length==3 && !std::memcmp(cmd.ssids[0].data,"net",3) &&
          !std::memcmp(cmd.probe+16,reporter,6) && cmd.common.length==sizeof(preq) &&
          !std::memcmp(cmd.probe+cmd.common.offset,preq,sizeof(preq)),"MLE and reporting BSSID in the named UMAC request");
    Data foreign=base;ie(foreign,255,outsider);
    receive(other,48,foreign,true);receive(other,6,foreign,true);receive(reporter,48,survey,true);
    receive(reporter,6,survey,true,false);receive(reporter,6,survey,false);drain();
    check(!m.mlResponseSeen && !m.mlResponseLinks,"other BSSID, frequency, DA and beacons cannot answer the request");
    receive(reporter,6,survey,true);drain();
    check(m.mlResponseSeen && !m.mlResponseLinks,"addressed response with RNR alone was heard");
    Data mle=basic;ie(mle,0,sta);
    Data response=base;
    auto indexed=outsider;indexed[2]|=2;++indexed[3];indexed.push_back(3);
    ie(response,255,indexed);ie(response,255,mle);ie(response,201,rnr);
    receive(reporter,6,response,true);m.supplicantChannel.pop();
    const auto *result=m.supplicantChannel.front();BSMlScanInfo info={};
    check(result && result->frequency==5240 && !std::memcmp(result->data+16,partner,6) &&
          BSMlBssInfo(result->data+36,result->length-36,&info) && info.linkId==1 &&
          !std::memcmp(info.address,basic.data()+4,6) && m.mlResponseLinks==2,
          "complete profile follows the reporter MLE past an unrelated indexed MLE and replaces a previous survey's direct entry");
    drain();
    scan(&target);
    for(unsigned i=0;i<24;++i)receive(reporter,6,survey,false);
    receive(reporter,6,response,true);
    check(m.mlResponseSeen && !m.mlResponseLinks && m.supplicantScanDrops &&
          m.supplicantChannel.queued()==24,"RX records the reply even when the connected event reserve prevents publication");
    drain();
    // A nontransmitted AP can be requested through its transmitting BSSID.
    // Its response carries the indexed Basic MLE outside the MBSSID profile.
    target.ie[6]=3;scan(&target);
    receive(reporter,6,response,true);drain();
    check(!m.mlResponseSeen && !m.mlResponseLinks,"a transmitter's own profile cannot answer for its named nontransmitted AP");
    Data child=base,he(22);he[0]=35;ie(child,255,he);
    ie(child,71,{2,0,9,83,2,0x11,0,85,1,3,0,0});
    ie(indexed,0,sta);
    // The nontransmitted reporter uses link 0 and its own contextual RNR ID.
    indexed[10]=0;ie(child,255,indexed);ie(child,255,basic);
    Data childRnr=rnr;childRnr[17]=3;ie(child,201,childRnr);
    receive(reporter,6,child,true);drain();
    check(m.mlResponseSeen && m.mlResponseLinks==2,"indexed profile from the transmitting BSSID answers for the nontransmitted reporter");
}
// The AP sends one HE beacon. Its second BSSID advertises its own SSID,
// capability and DTIM, inherits the rate set, and excludes a parent vendor IE.
static void multipleBssidSelection() {
    Fixture f;auto &m=f.m;roamFixture(f);
    const uint8_t parent[]={2,1,2,3,4,4},child[]={2,1,2,3,4,5};
    uint8_t desc[48]={};desc[7]=64;desc[42]=1;desc[40]=52;
    auto &frame=m.txScratch;frame[0]=0x80;std::memset(frame+4,255,6);
    std::memcpy(frame+10,parent,6);std::memcpy(frame+16,parent,6);
    std::vector<uint8_t> ies={0,4,'m','a','i','n',1,2,0x82,0x84,5,4,0,2,0,0,221,2,7,9,255,22,35};
    ies.resize(ies.size()+21,0); // HE MAC, PHY and <=80 MHz MCS map
    // The nontransmitted profile continues in the next MBSSID element.
    const uint8_t profile[]={71,12,2,0,9,83,2,0x11,0,0,3,'A','P','2',
                             71,14,2,0,11,85,3,1,4,0,255,4,56,1,221,0};
    ies.insert(ies.end(),profile,profile+sizeof(profile));
    const uint8_t childMl[]={255,15,107,0x30,3,12,2,0,0,0,0,0x91,4,8,1,0,1};
    ies.insert(ies.end(),childMl,childMl+sizeof(childMl));
    std::memcpy(frame+36,ies.data(),ies.size());m.scanning=true;
    m.reportScanFrame({desc,sizeof(desc)},static_cast<unsigned>(36+ies.size()));m.scanning=false;
    check(m.supplicantChannel.queued()==2,"passive scan reports transmitting and nontransmitted BSSes");
    m.supplicantChannel.pop();const auto *event=m.supplicantChannel.front();
    six::Beacon parsed;
    check(event && parsed.parse({event->data,event->length}) && !std::memcmp(parsed.bssid,child,6) &&
          !std::memcmp(parsed.ssid,"AP2",3) && parsed.capabilities==0x11 && parsed.dtimPeriod==4 && parsed.rateCount==2,
          "nontransmitted profile has its own identity, capabilities and inherited rates");
    BSMlScanInfo childInfo={};
    check((event->flags&BS_SCAN_ML_REPORTER) && BSMlBssInfo(parsed.elements.data,parsed.elements.size,&childInfo) &&
          childInfo.address[5]==0x91 && childInfo.mldId==1 && childInfo.linkId==4,
          "frame-body MLE goes to the nontransmitted BSSID matching its AP MLD ID");
    for(size_t i=0;i<parsed.elements.size;i+=2+parsed.elements.data[i+1])
        check(parsed.elements.data[i]!=221 && parsed.elements.data[i]!=71,"child omits excluded parent elements");
    m.supplicantChannel.pop();
    // The same saved ESS is also available through the nontransmitted BSS.
    m.externalAssociation.value.ssidLength=3;std::memcpy(m.externalAssociation.value.ssid,"AP2",3);
    BSSupplicantRoam roam={};roam.leave=roamRequest(f);roam.frequency=2412;roam.ssidLength=3;
    std::memcpy(roam.bssid,child,6);std::memcpy(roam.ssid,"AP2",3);
    check(m.roamSupplicant(roam)==Error::None,"retained profile can be selected");
    BSSupplicantAuth req={};req.cookie=1;req.frequency=2412;req.ssidLength=3;req.length=30;
    std::memcpy(req.ssid,"AP2",3);std::memcpy(req.bssid,child,6);req.frame[0]=0xb0;req.frame[26]=1;
    std::memcpy(req.frame+4,child,6);std::memcpy(req.frame+10,m.radio.ic_myaddr,6);std::memcpy(req.frame+16,child,6);
    m.trace.events.clear();
    check(m.authenticateSupplicant(req)==Error::None && !m.authorized(),"new profile authenticates with port closed");
    bool configured=false;
    for(const auto &e:m.trace.events)if(isCommand(e,LinkConfiguration)) {
        const auto cmd=payload<wire::LinkConfiguration>(e);
        if(cmd.action==2 && cmd.bssidIndex==1 && !std::memcmp(cmd.referenceBssid,parent,6))configured=true;
    }
    check(configured,"firmware link tracks the transmitting BSSID and profile index");
}
static void roamInPlace() {
    Fixture f;auto &m=f.m;roamFixture(f);
    const auto g=m.supplicantChannel.generation();const auto links=m.owner.links.size();
    check(m.deauthenticateSupplicant(roamRequest(f))==Error::None,"in-place roam teardown");
    check(m.enabled && !m.station && !m.phy && m.roamInPlaceCount==1 && !m.roamRestartCount,"firmware kept running, RoamInPlace counted");
    for(const auto &e:m.trace.events)check(e.kind!="stop" && e.kind!="start" && e.kind!="management-queue","no restart and no frame");
    // mac80211 ieee80211_set_disassoc with iwlmld: MAC not associated, BA
    // sessions, keys, TX queues and the station removed, then the link
    // deactivated, removed and re-added and the PHY context removed.
    const auto &e=m.trace.events;
    check(e.size()==13,"in-place teardown operation count");
    check(isCommand(e[0],MacConfiguration) && payload<wire::MacConfiguration>(e[0]).action==2 && !payload<wire::MacConfiguration>(e[0]).associated &&
          payload<wire::MacConfiguration>(e[0]).filters==wire::stationMacFilters(false),"MAC MODIFY not associated");
    check(isCommand(e[1],ba::BaidConfiguration),"BAID of the left BSS removed");
    const auto k0=payload<wire::SecurityKey>(e[2]),k1=payload<wire::SecurityKey>(e[3]),k4=payload<wire::SecurityKey>(e[4]);
    check(isCommand(e[2],SecurityKey) && k0.action==3 && k0.id==0 && !(k0.flags&0x48) &&
          isCommand(e[3],SecurityKey) && k1.action==3 && k1.id==1 && (k1.flags&0x48) &&
          isCommand(e[4],SecurityKey) && k4.action==3 && k4.id==4,"PTK, GTK and IGTK removed before the station");
    check(e[5].kind=="remove-data-queue" && e[6].kind=="remove-management-queue","TX queues removed before the station");
    check(isCommand(e[7],StationRemove) && !payload<wire::StationRemove>(e[7]).id,"STA_REMOVE station 0");
    const auto deactivate=payload<wire::LinkConfiguration>(e[8]),removed=payload<wire::LinkConfiguration>(e[9]),added=payload<wire::LinkConfiguration>(e[10]);
    check(isCommand(e[8],LinkConfiguration) && deactivate.action==2 && deactivate.modifications==wire::LinkModifyActive && !deactivate.active && !deactivate.phy,
          "LINK MODIFY inactive on the bound PHY");
    check(isCommand(e[9],LinkConfiguration) && removed.action==3 && removed.phy==0xff && isCommand(e[10],LinkConfiguration) && added.action==1 && added.phy==0xff,
          "LINK REMOVE then ADD (non-MLO unassign)");
    check(isCommand(e[11],PhyContext) && payload<wire::PhyContext>(e[11]).action==3,"PHY REMOVE last");
    check(e[12].kind=="keys-reset","host key state cleared after the firmware removed them");
    check(!m.keys.active(0,false) && !m.keys.active(1,true) && !m.integrityKeys.active(4) && !m.blockAck.reorder.forTid(0),"no key or BA session of the left BSS");
    check(m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1 && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_STATE,
          "one new epoch acknowledges the teardown");
    check(m.roamHold && m.roamPreviousValid && !m.roamTeardown && m.owner.links.size()==links,"link held for the next BSS");
    // The next BSS: no firmware start, a new PHY and one station, the new BSS.
    FirmwareTables tables;tables.stations.assign(1,std::vector<uint8_t>(f.node.ni_bssid,f.node.ni_bssid+6));tables.keys={{0,0},{1,0x48},{4,0x48}};
    tables.apply(m.trace);check(tables.stations.empty() && tables.keys.empty(),"firmware model: no station or key left");
    const uint8_t next[6]={0x10,0x11,0x12,0x13,0x14,0x99};std::memcpy(f.node.ni_bssid,next,6);
    m.trace.events.clear();m.radio.ic_state=IEEE80211_S_AUTH;
    check(m.authenticate()==Error::None && m.station && m.phy,"next BSS authenticates on the running firmware");
    for(const auto &event:m.trace.events)check(event.kind!="start" && event.kind!="stop","no restart for the next BSS");
    check(isCommand(m.trace.events[0],PhyContext) && payload<wire::PhyContext>(m.trace.events[0]).action==1,"PHY ADD for the next BSS");
    tables.apply(m.trace);check(tables.stations.size()==1 && !std::memcmp(tables.stations[0].data(),next,6),"exactly one station, the next BSS");
}
// A step the firmware refuses (or a TX queue that never drains) falls back to
// the firmware restart, which clears what the in-place teardown left.
static void roamFallback() {
    for(size_t step=1;step<=12;++step) {
        Fixture f;auto &m=f.m;roamFixture(f);m.trace.failAt=step;
        const auto g=m.supplicantChannel.generation();
        check(m.deauthenticateSupplicant(roamRequest(f))==Error::None,"failed in-place step still completes the teardown");
        check(!m.enabled && !m.station && !m.phy && m.roamRestartCount==1 && !m.roamInPlaceCount,"restart fallback counted");
        check(std::count_if(m.trace.events.begin(),m.trace.events.end(),[](const Event &e){return e.kind=="stop";})==1,"firmware stopped once");
        check(!m.keys.active(0,false) && !m.keys.active(1,true) && !m.integrityKeys.active(4) && !m.blockAck.reorder.forTid(0),"fallback clears keys and BA");
        check(m.supplicantChannel.generation()==g+1 && m.supplicantChannel.queued()==1,"one new epoch either way");
        check(m.roamHold && m.roamPreviousValid,"the fallback keeps the roam hold");
    }
    // Closing the port drains data; a management frame (an ADDBA response)
    // whose TX report never comes keeps its queue busy.
    Fixture f;auto &m=f.m;roamFixture(f);m.management.inFlight=1;
    check(m.deauthenticateSupplicant(roamRequest(f))==Error::None && !m.enabled && m.roamRestartCount==1,"undrained TX queue falls back to the restart");
    check(m.trace.events.front().kind=="stop","nothing is sent while frames are in flight");
    // Not set up by authentication (no PHY context): nothing to tear down in place.
    Fixture n;auto &q=n.m;roamFixture(n);q.phy=false;
    check(q.deauthenticateSupplicant(roamRequest(n))==Error::None && !q.enabled && q.roamRestartCount==1,"no PHY context: restart");
}
// #92: mac80211 ieee80211_mgd_auth tears the old association down without a
// frame; the authorized link is not reported down until the next BSS
// authorizes its port or the hold ends. Every other stop ends both.
static void roamTeardown() {
    Fixture f;auto &m=f.m;connected(f);std::memcpy(m.externalAssociation.value.bssid,f.node.ni_bssid,6);
    check(m.authorized(),"roam fixture starts authorized");
    BSSupplicantDeauthenticate roam={};roam.reason=1;roam.flags=BS_SUPPLICANT_DEAUTH_ROAM;std::memcpy(roam.peer,f.node.ni_bssid,6);
    const auto links=m.owner.links.size();
    check(m.deauthenticateSupplicant(roam)==Error::None && !m.enabled && !m.keys.materialPresent,"roam teardown stops the epoch and erases keys");
    for(const auto &event:m.trace.events)check(event.kind!="management-queue","no deauthentication frame to the old AP");
    check(m.owner.links.size()==links,"the link is not reported down for the roam");
    check(m.roamHold && m.roamPreviousValid && !std::memcmp(m.roamPrevious,f.node.ni_bssid,6) &&
          m.roamClock.delay==BS_SUPPLICANT_ROAM_HOLD_MS && !m.roamTeardown,"hold armed for the left BSS");
    // The next BSS: closed port and key changes keep the link, authorization ends the hold.
    BSSupplicantPort port={};check(m.portSupplicant(port)==Error::None && m.owner.links.size()==links,"closed port keeps the held link");
    check(m.activateRuntime(true)==Error::None && m.enabled && !m.policyBlocked(),"the next BSS starts fresh firmware");
    m.station=true;
    m.radio.ic_state=IEEE80211_S_RUN;m.externalAssociation.connected=true;
    const uint8_t next[6]={2,0,0,0,0,9};m.externalSecurity.associate(next,true);
    const uint8_t material[16]={2};auto accepted=[](void *,const wire::SecurityKey &){return Error::None;};
    check(m.keys.install(0,false,material,16,0,0,nullptr,accepted)==Error::None &&
          m.keys.install(1,true,material,16,0,0,nullptr,accepted)==Error::None,"next BSS keys");
    const auto cancelled=m.roamClock.cancelled;
    port.authorized=1;check(m.portSupplicant(port)==Error::None && m.authorized() && !m.roamHold &&
          m.owner.links.size()==links+1 && m.owner.links.back()==(kIONetworkLinkValid|kIONetworkLinkActive) &&
          m.roamClock.cancelled==cancelled+1,"authorization of the next BSS ends the hold, link active");
    port.authorized=0;check(m.portSupplicant(port)==Error::None && m.owner.links.back()==kIONetworkLinkValid,"later closure reports the link down");
    // The hold is bounded.
    Fixture g;auto &h=g.m;connected(g);roam.flags=BS_SUPPLICANT_DEAUTH_ROAM;std::memcpy(roam.peer,g.node.ni_bssid,6);
    check(h.deauthenticateSupplicant(roam)==Error::None && h.roamHold,"second roam teardown");
    const auto held=h.owner.links.size();ItlMld::roamAction(&h,nullptr);
    check(!h.roamHold && h.roamHoldExpiries==1 && h.owner.links.size()==held+1 && h.owner.links.back()==kIONetworkLinkValid,
          "an unfinished roam reports the link down when the hold ends");
    ItlMld::roamAction(&h,nullptr);check(h.owner.links.size()==held+1,"expiry acts once");
    check(h.roamPreviousValid,"the left BSS stays the Current AP after the hold");
    // A later stop of any other kind forgets the left BSS.
    h.enabled=true;check(h.disable() && !h.roamPreviousValid && !h.roamHold,"ordinary stop forgets the roam");
    // Plain local deauthentication: frame sent, link down, nothing remembered.
    Fixture plain;auto &q=plain.m;connected(plain);BSSupplicantDeauthenticate leave={};leave.reason=3;std::memcpy(leave.peer,plain.node.ni_bssid,6);
    check(q.deauthenticateSupplicant(leave)==Error::None && !q.roamHold && !q.roamPreviousValid &&
          q.owner.links.back()==kIONetworkLinkValid,"plain deauthentication reports the link down");
    // ROAM without an association: nothing to hold, no frame either.
    Fixture idle;auto &i=idle.m;connected(idle);i.externalAssociation.connected=false;
    leave.flags=BS_SUPPLICANT_DEAUTH_ROAM;std::memcpy(leave.peer,idle.node.ni_bssid,6);
    check(i.deauthenticateSupplicant(leave)==Error::None && !i.roamHold && !i.roamPreviousValid && i.owner.links.back()==kIONetworkLinkValid,
          "roam flag before association is a plain reset");
    for(const auto &event:i.trace.events)check(event.kind!="management-queue","roam flag never transmits");
    // LINK observation.
    BSSupplicantLink link;i.linkStatus(link);check(link.version==BS_SUPPLICANT_ABI_VERSION && link.size==sizeof(link) && !link.associated &&
          !link.signalDbm && link.generation==i.supplicantChannel.generation(),"no association, empty link observation");
    Fixture live;auto &l=live.m;connected(live);l.externalAssociation.value.frequency=2412;
    std::memcpy(l.externalAssociation.value.bssid,live.node.ni_bssid,6);
    for(int k=0;k<4;++k)l.linkSignal.beacon(-61);
    l.linkStatus(link);check(link.associated && link.frequency==2412 && link.beacons==4 && link.signalDbm==-61 &&
          !std::memcmp(link.bssid,live.node.ni_bssid,6),"associated link reports the beacon average");
}
// #673 a 6 GHz node through the production members: queryMcc fills the 6 GHz
// channel table from a UHB map (80/160 MHz bits, 80/160 allowed), nodeChannel
// reads the 6 GHz number and band from the node's channel pointer while the
// 2.4/5 GHz table keeps its own number 37 apart, negotiate() picks HE80 from
// the AP's 6 GHz Operation and refuses an AP without HE 6 GHz capabilities
// (Link::refused), authenticate() programs PHY_BAND_6, and the association
// takes its limits from the HE 6 GHz element. A later map closing the band
// clears the node's channel and ends the link as on 2.4/5 GHz.
static std::vector<uint8_t> sixReply(bool open) {
    auto p=mccReply(0,0x3030,7,{9,25});put32(p.data()+8,ht::RegulatoryAllow80|ht::RegulatoryAllow160);put32(p.data()+20,110);
    for(unsigned i=2;i<110;++i){const auto n=p.size();p.resize(n+4);put32(p.data()+n,i>=51 && open?0xe09U:0U);}
    return p;
}
static std::vector<uint8_t> sixGhzBss(bool sixCapability) {
    std::vector<uint8_t> v;
    const uint8_t cap[]={255,22,35, 0x01,0x00,0x80,0x10,0x00,0x00, 0x04,0x20,0x08,0,0,0,0,0,0,0x80,0, 0xfa,0xff,0xfa,0xff};
    // HE Operation with 6 GHz Operation Information: primary 37, 80 MHz, LPI, CCFS0 39.
    const uint8_t op[]={255,12,36, 0xf4,0x3f,0x02,0x15,0xfc,0xff, 37,0x02,39,0,6};
    const uint8_t six[]={255,3,59,0xbd,0x36}; // density 5, exponent 7, MPDU 11454
    const uint8_t wmm[26]={221,24,0,0x50,0xf2,2,1,1,0x81,0,0x03,0xa4,0,0,0x27,0xa4,0,0,0x42,0x43,0x5e,0,0x62,0x32,0x2f,0};
    // Local EIRP 20/40/80 MHz and regulatory client PSD for the four subchannels.
    const uint8_t tpe[]={195,4,0x02,40,38,36, 195,5,0x1b,10,11,12,13};
    v.insert(v.end(),cap,cap+sizeof(cap));v.insert(v.end(),op,op+sizeof(op));
    if(sixCapability)v.insert(v.end(),six,six+sizeof(six));
    v.insert(v.end(),wmm,wmm+sizeof(wmm));v.insert(v.end(),tpe,tpe+sizeof(tpe));return v;
}
static void sixGhzNode() {
    Fixture f(true);auto &m=f.m;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.sku=0x1f;m.nvm.count=110;
    for(unsigned i=51;i<110;++i)m.nvm.channels[i]=0xe09;
    m.device.profiles={sixReply(true)};
    check(m.queryMcc(0x3030,7)==Error::None && m.sixBand.enabledCount()==59,"6 GHz: the UHB map opens the band");
    check(m.sixChannels[9].ic_flags==(IEEE80211_CHAN_5GHZ|IEEE80211_CHAN_OFDM) && m.sixChannels[9].ic_freq==6135 &&
          m.sixChannels[0].ic_freq==5955 && m.sixChannels[58].ic_freq==7115,"6 GHz: channel table at 5955 + 20 i MHz, OFDM, active");
    unsigned number=0;ht::Band band=ht::Band::Ghz24;
    m.radio.ic_channels[37].number=37;f.node.ni_chan=&m.radio.ic_channels[37];
    check(m.nodeChannel(&f.node,number,band) && number==37 && band==ht::Band::Ghz5,"ic_channels[37] stays a 5 GHz number");
    f.node.ni_chan=&m.sixChannels[9];
    check(m.nodeChannel(&f.node,number,band) && number==37 && band==ht::Band::Ghz6,"a sixChannels node: 6 GHz channel 37");
    auto refused=sixGhzBss(false);f.node.ni_rsnie_tlv=refused.data();f.node.ni_rsnie_tlv_len=static_cast<uint32_t>(refused.size());
    m.negotiate(&f.node,37,ht::Band::Ghz6);
    check(m.negotiation.refused() && !m.negotiation.chandef.he && m.negotiation.chandef.band==ht::Band::Ghz6,
          "no HE 6 GHz Band Capabilities: the 6 GHz connection is refused");
    auto bss=sixGhzBss(true);f.node.ni_rsnie_tlv=bss.data();f.node.ni_rsnie_tlv_len=static_cast<uint32_t>(bss.size());
    m.negotiate(&f.node,37,ht::Band::Ghz6);
    const auto &c=m.negotiation.chandef;
    check(!m.negotiation.refused() && c.he && c.band==ht::Band::Ghz6 && c.width==80 && c.center==39 &&
          m.sixPermissions[33].eighty && m.sixPermissions[37].oneSixty && !m.sixPermissions[37].threeTwenty,
          "6 GHz HE80 from the map's permissions");
    check(m.negotiation.request.sixBytes().size==5 && !m.negotiation.request.htBytes().size && !m.negotiation.request.vhtBytes().size,
          "6 GHz request: HE 6 GHz element, no HT or VHT");
    m.trace.events.clear();
    check(m.authenticate()==Error::None,"6 GHz authentication");
    auto phy=linuxPhy(1,37);phy[12]=2;phy[13]=2;phy[14]=0;phy[28]=4;
    check(isCommand(m.trace.events[0],PhyContext) && m.trace.events[0].bytes==phy,"PHY_CONTEXT PHY_BAND_6, channel 37, MODE80");
    // mac80211.c:1224-1225: AP_TX_POWER_CONSTRAINTS_CMD after LINK activation, before STA_CONFIG.
    std::vector<uint8_t> power(28,127);put16(power.data(),0);put16(power.data()+2,0);power[4]=40;power[5]=38;power[6]=36;
    for(unsigned i=0;i<4;++i)power[9+i]=static_cast<uint8_t>(10+i);power[25]=power[26]=power[27]=0;
    const auto &e=m.trace.events;
    check(e.size()>4 && isCommand(e[1],LinkConfiguration) && isCommand(e[2],LinkConfiguration) && isCommand(e[3],ApTxPowerConstraints) &&
          e[3].bytes==power && isCommand(e[4],StationConfiguration),"AP_TX_POWER_CONSTRAINTS LPI with the AP's envelope after activation");
    const auto own=m.ownCapabilities();
    m.negotiation.associate(own,{bss.data(),bss.size()});
    check(m.negotiation.peer.six && m.negotiation.peer.he && m.negotiation.peer.maxAmsdu==11454,"6 GHz peer limits from the HE 6 GHz element");
    m.trace.events.clear();check(m.associate()==Error::None,"6 GHz association");
    const auto &a=m.trace.events;
    check(a.size()==5 && isCommand(a[0],StationConfiguration) && a[0].bytes[56]==5,"STA_CONFIG A-MPDU density from the HE 6 GHz element");
    check(isCommand(a[1],RateConfiguration) && a[1].bytes[9]==3 && bigsurf::u16(a[1].bytes.data()+14)==0x950 &&
          bigsurf::u16(a[1].bytes.data()+40)==11454,"TLC HE mode, OFDM rates only, 11454-byte MPDUs");
    check(isCommand(a[2],MacConfiguration) && a[2].bytes[24]==1,"MAC_CONFIG he_support");
    // A later map closes 6 GHz: the node's channel loses its flags and the
    // operating link ends as a forbidden 2.4/5 GHz channel does.
    check(m.supplicantChannel.bind(&m),"owner lease");m.externalAssociation.connected=true;
    m.externalSecurity.associate(f.node.ni_bssid,false);
    m.trace.events.clear();BSSupplicantPort port={};port.authorized=1;
    check(m.portSupplicant(port)==Error::None && m.authorized() && m.trace.events.size()==1 &&
          isCommand(m.trace.events[0],RateConfiguration) && m.trace.events[0].bytes[8]==2,"authorized 6 GHz TLC at 80 MHz");
    m.radio.ic_state=IEEE80211_S_RUN;m.station=true;
    m.device.profiles={sixReply(false)};m.queueMcc({usChub,4});ItlMld::watchdogAction(&m,nullptr);
    check(!m.sixChannels[9].ic_flags && !m.enabled && !m.station,"6 GHz closed by the map: the 6 GHz link ends");
}
static void topResetAbandonBoundaries() {
    ItlMld m;m.enabled=false;m.device.topResetRequired=true;m.device.topResetPrepared=false;
    m.fail(Error::Firmware);
    check(!m.faultRecoverable && m.device.abandonTopResetCalls==1 && m.device.topResetRequired && !m.device.topResetPrepared,
          "disabled unbound interface parks only an unprepared TOP-reset request");

    // Running legacy interface (!supplicantChannel.bound() && enabled): a real
    // hardware TOP_FATAL_ERR executes the CNVi reset and restarts legacy Wi-Fi.
    Fixture legacy;auto &lm=legacy.m;lm.enabled=true;lm.stackNewState=[](Radio *,int,int){return 0;};
    lm.device.observeTopFatal(0x02000028);
    lm.fail(Error::Firmware);
    check(lm.recoveryRequests==1 && lm.enabled && lm.device.topResetExecutions==1 &&
          lm.device.topResetTx.state()==bigsurf::cnvi::WifiResetTransaction::State::Idle &&
          lastStringProperty(lm.owner,"RecoveryState")=="runtime-restarted-legacy",
          "running legacy interface auto-recovers a real TOP_FATAL_ERR instead of parking Required");

    // A bound supplicant can hit a busy Bluetooth peer when it asks for a
    // fresh runtime after TOP_FATAL_ERR. The next epoch retries the same reset.
    Fixture busy;auto &bm=busy.m;
    check(bm.supplicantChannel.bind(&busy),"bind the owner before the hardware fault");
    bm.enabled=true;bm.device.observeTopFatal(0x02000028);bm.fail(Error::Firmware);
    bm.device.topResetPeerAvailable=false;
    check(bm.activateRuntime(true)==Error::Busy && bm.recoveryRequests==2 &&
          bm.supplicantChannel.front() && bm.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY &&
          bm.device.hasPendingTopResetRequest(),"peer contention preserves a bounded firmware recovery epoch");
    bm.device.topResetPeerAvailable=true;
    check(bm.activateRuntime(true)==Error::None && bm.enabled && bm.device.topResetExecutions==1,
          "the same hardware reset completes when the peer admits the next start");

    // A second TOP fatal concurrent with finishTopReset(true) in activateRuntime()
    // sets topResetTerminal and is non-recoverable even for a bound supplicant.
    ItlMld second;second.enabled=false;int ownerTag=1;
    check(second.supplicantChannel.bind(&ownerTag),"bind supplicant for terminal second-fatal check");
    second.device.observeTopFatal(0x02000028);second.device.secondFatalOnFinish=true;
    check(second.activateRuntime(true)==Error::NotReady && second.device.topResetFailed() && !second.faultRecoverable,
          "second TOP fatal during runtime completion is terminal and non-recoverable");
}
static void attachFirmwareRetries() {
    // 1. Clean attach: one attempt, no stop or failure records.
    {
        ItlMld m;
        check(m.attachFirmware() && m.device.startCounters.attempts==1 && m.device.startCounters.retries==0 &&
              m.device.startBegins==1 && m.device.startFinishes==1 && m.trace.events.size()==2 &&
              m.trace.events[0].kind=="start" && m.trace.events[1].kind=="initialize-phy" &&
              m.device.finishTopResetCalls==1 && m.device.lastTopResetWifiReady &&
              !m.owner.attachFailureCaptured && !m.owner.attachInitRetryPublished && !m.owner.attachFailurePublished,
              "clean attach: one start and initialize-phy, no stop");
    }
    // 2. Surface boot fault (#870 + #528): start succeeds, initialize-phy hits
    // Error::Firmware with TOP_FATAL_ERR 0x02000028 at INIT_EXTENDED_CFG_CMD,
    // captured before stopAndQuiesce(), attempt 2 executes the coordinated TOP
    // reset and succeeds.
    {
        ItlMld m;m.phyScript={Error::Firmware,Error::None};m.phyTopFatalHw={0x02000028,0};
        check(m.attachFirmware() && m.device.startCounters.attempts==2 && m.device.startCounters.retries==1 &&
              m.trace.events.size()==5 && m.trace.events[0].kind=="start" && m.trace.events[1].kind=="initialize-phy" &&
              m.trace.events[2].kind=="stop" && m.trace.events[3].kind=="start" && m.trace.events[4].kind=="initialize-phy" &&
              m.trace.events[3].epoch>m.trace.events[0].epoch && m.device.topResetPrepares==1 && m.device.topResetExecutions==1 &&
              m.device.finishTopResetCalls==2 && m.device.lastTopResetWifiReady &&
              m.device.topResetTx.state()==bigsurf::cnvi::WifiResetTransaction::State::Idle && !m.device.topResetFailed() &&
              m.owner.attachFailureCaptured==1 && m.owner.attachInitRetryPublished==1 && !m.owner.attachFailurePublished,
              "initialize-phy 0x02000028 TOP fatal recovers on attempt 2 via coordinated TOP reset with init retry recorded");
    }
    // 2b. Boot-time 0x02000028 when BigSurfBluetooth publishes during waitTopResetPeer
    // recovers on attempt 2 without burning remaining attach attempts.
    {
        ItlMld m;m.phyScript={Error::Firmware,Error::None};m.phyTopFatalHw={0x02000028,0};
        m.device.topResetPeerAvailable=false;m.device.peerPublishesDuringWait=true;
        check(m.attachFirmware() && m.device.peerWaitCalls==1 && m.device.startCounters.attempts==2 &&
              m.device.topResetExecutions==1 && !m.owner.attachFailurePublished,
              "attachFirmware waits for delayed Bluetooth publication before spending attempt 2");
    }
    // 3. Timeout in initialize-phy also retries and recovers on attempt 2.
    {
        ItlMld m;m.phyScript={Error::Timeout,Error::None};
        check(m.attachFirmware() && m.device.startCounters.attempts==2 && m.device.startCounters.retries==1 &&
              m.owner.attachFailureCaptured==1 && m.owner.attachInitRetryPublished==1 && !m.owner.attachFailurePublished,
              "initialize-phy timeout recovers on attempt 2");
    }
    // 4. Unified 3-attempt budget across startFirmwareOnce() and initializePhy().
    {
        ItlMld m;
        m.device.startScript={{false,Error::Firmware},{true,Error::None},{true,Error::None}};
        m.phyScript={Error::Firmware,Error::None};
        check(m.attachFirmware() && m.device.startCounters.attempts==3 && m.device.startCounters.retries==2 &&
              countKind(m,"start")==3 && countKind(m,"initialize-phy")==2 && countKind(m,"stop")==2 &&
              m.owner.attachFailureCaptured==1 && m.owner.attachInitRetryPublished==1 && !m.owner.attachFailurePublished,
              "mixed start + initialize-phy failures share the 3-attempt Linux budget");
    }
    // 5. Permanent initialize-phy firmware fault across all 3 attempts.
    {
        ItlMld m;m.phyScript={Error::Firmware,Error::Firmware,Error::Firmware};
        check(!m.attachFirmware() && m.device.startCounters.attempts==3 && m.device.startCounters.retries==2 &&
              countKind(m,"start")==3 && countKind(m,"initialize-phy")==3 && countKind(m,"stop")==3 &&
              m.owner.attachFailureCaptured==3 && m.owner.attachInitRetryPublished==1 && m.owner.attachFailurePublished==1 &&
              m.device.abandonTopResetCalls==1,
              "permanent initialize-phy firmware fault stops after 3 attempts and publishes final attach failure");
    }
    // 6. Non-retryable initialize-phy errors fail on attempt 1 without retrying.
    for(const auto err:{Error::Invalid,Error::Unsupported,Error::DeviceGone,Error::Thermal}) {
        ItlMld m;m.phyScript={err};
        check(!m.attachFirmware() && m.device.startCounters.attempts==1 && m.device.startCounters.retries==0 &&
              countKind(m,"stop")==1 && m.owner.attachFailureCaptured==1 && m.owner.attachFailurePublished==1,
              "non-retryable initialize-phy error stops after 1 attempt");
    }
    // 7. Non-retryable start errors fail on attempt 1 without retrying.
    for(const auto err:{Error::Invalid,Error::NoMemory,Error::DeviceGone}) {
        ItlMld m;m.device.startScript={{false,err}};
        check(!m.attachFirmware() && m.device.startCounters.attempts==1 && m.device.startCounters.retries==0 &&
              countKind(m,"initialize-phy")==0 && m.owner.attachFailurePublished==1,
              "non-retryable start error stops after 1 attempt");
    }
    // 8. Unacknowledged DMA stop after initialize-phy failure ends retries immediately.
    {
        ItlMld m;m.phyScript={Error::Firmware};m.trace.failAt=3; // start (1), initialize-phy (2), stop (3)
        check(!m.attachFirmware() && m.device.dmaQuarantined() && m.device.startCounters.attempts==1 &&
              m.device.startCounters.retries==0 && m.owner.attachFailureCaptured==1 && m.owner.attachFailurePublished==1,
              "unacknowledged DMA stop ends attach retries immediately");
    }
    // 9. Device gone after stop ends retries immediately.
    {
        ItlMld m;m.phyScript={Error::Firmware};m.device.goneAfterStop=true;
        check(!m.attachFirmware() && !m.device.devicePresent() && m.device.startCounters.attempts==1 &&
              m.device.startCounters.retries==0 && m.owner.attachFailureCaptured==1 && m.owner.attachFailurePublished==1,
              "missing PCI device after stop ends attach retries immediately");
    }
    // 10. The start's internal stop is not acknowledged (NotReady, DMA quarantined),
    // then attach's own stop is: the next attempt runs, as Linux retries any load error.
    {
        ItlMld m;m.device.startScript={{false,Error::NotReady},{true,Error::None}};
        check(m.attachFirmware() && !m.device.dmaQuarantined() && m.device.startCounters.attempts==2 &&
              m.device.startCounters.retries==1 && countKind(m,"start")==2 && countKind(m,"stop")==1 &&
              countKind(m,"initialize-phy")==1 && !m.owner.attachFailurePublished,
              "unacknowledged internal stop followed by an acknowledged stop retries the start");
    }
    // 11. A failed product-reset handshake is final inside this attach budget;
    // no ordinary firmware attempt runs after the shared reset authority failed.
    {
        ItlMld m;m.device.startScript={{false,Error::NotReady}};m.device.topResetTerminal=true;
        check(!m.attachFirmware() && m.device.startCounters.attempts==1 && m.device.startCounters.retries==0 &&
              m.device.finishTopResetCalls==1 && !m.device.lastTopResetWifiReady,
              "TOP-reset failure ends attach without an uncontrolled retry loop");
    }
    // 12. Bluetooth readiness is joint telemetry, not authority to tear down a
    // Wi-Fi function that completed its own initialization.
    {
        ItlMld m;m.device.topResetPending=true;m.device.topResetJoint=false;
        check(m.attachFirmware() && m.device.startCounters.attempts==1 && m.device.startCounters.retries==0 &&
              countKind(m,"start")==1 && countKind(m,"initialize-phy")==1 && m.device.finishTopResetCalls==1 &&
              !m.device.topResetTerminal,
              "Bluetooth restart failure leaves successful Wi-Fi attach usable");
    }
}
// Idle 5 s vs active 10 Hz watchdog cadence (#1041): an associated idle link
// sleeps 5000 ms per tick; starting a scan, session-start wait, auth TX report
// budget, in-flight data/management TX, reorder hole, MCC work or deferred loss
// keeps or re-arms 100 ms immediately without waiting out the 5000 ms sleep.
static void watchdogCadence() {
    Fixture f;connected(f);auto &m=f.m;
    m.externalAuthTicks=0;m.scanning=false;m.scanTicks=0;m.authenticationPending=false;m.sessionTicks=0;
    const unsigned w0=stackWatchdogs;
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==5000 && m.watchdogIdleCadence,"connected idle link arms 5000 ms watchdog");
    ItlMld::watchdogAction(&m,nullptr);
    check(stackWatchdogs==w0+1 && m.watchdogTicks==0 && m.watchdogClock.delay==5000,
          "each 5000 ms idle tick runs ieee80211_watchdog once");
    m.data.inFlight=1;
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==100 && !m.watchdogIdleCadence,"pending data TX keeps 100 ms watchdog cadence");
    m.data.inFlight=0;m.management.inFlight=1;
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==100 && !m.watchdogIdleCadence,"pending management TX keeps 100 ms watchdog cadence");
    m.management.inFlight=0;
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==5000 && m.watchdogIdleCadence,"draining TX returns watchdog to 5000 ms idle cadence");
    const auto req=scanRequest(m);
    check(m.scanSupplicant(&req)==Error::None,"connected scan request accepted");
    check(m.scanning && m.scanTicks>0 && m.watchdogClock.delay==100 && !m.watchdogIdleCadence,
          "starting a scan re-arms 100 ms watchdog immediately");
    m.scanning=false;m.scanTicks=0;
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==5000 && m.watchdogIdleCadence,"finishing scan returns to 5000 ms cadence");
    m.sessionRequested=false;
    check(m.protectSession(true)==Error::None && m.authenticationPending && m.sessionTicks==10 &&
          m.watchdogClock.delay==100 && !m.watchdogIdleCadence,
          "session-start wait re-arms 100 ms watchdog immediately");
    check(m.cancelSession()==Error::None,"session cancelled cleanly");
    ItlMld::watchdogAction(&m,nullptr);
    check(m.watchdogClock.delay==5000 && m.watchdogIdleCadence,"idle again after session cancel");
    m.supplicantOperations=1;
    BSSupplicantDisconnected loss={};loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;
    m.connectionLost(loss,2412);
    check(m.lossPending && m.watchdogClock.delay==100 && !m.watchdogIdleCadence,
          "deferred connection loss during outer operation re-arms 100 ms immediately");
    m.supplicantOperations=0;m.finishConnectionLoss();
}
// Firmware power-save registry readout ("FirmwarePowerSave", #908): pure
// classification of Linux mld/power.c DEVICE_POWER_CMD (0x77) + MAC_PM_POWER_TABLE
// (0xa9) payloads and production ItlMld transitions across attach, runtime
// activation, radio off/on, sleep/wake, restart and unacknowledged DMA stop.
static unsigned countStringProperty(const HostController &c,const char *name) {
    unsigned n=0;for(const auto &p:c.stringProperties)if(p.first==name)++n;
    return n;
}
static void firmwarePowerSaveTelemetry() {
    // 1. Pure mld/power.c mapping across CAM, BPS unassociated, default PS,
    // short low-latency PS, WoWLAN D3, stopped, suspended and quarantined.
    const auto cam=wire::stationMacPower(0);
    check(std::string(wire::firmwarePowerSave(false,false,false,0,cam))=="stopped","awake stopped firmware");
    check(std::string(wire::firmwarePowerSave(false,true,false,0,cam))=="suspended","sleeping stopped firmware");
    check(std::string(wire::firmwarePowerSave(true,true,true,0,cam))=="unknown-quarantined","unacknowledged DMA stop overrides all modes");
    check(std::string(wire::firmwarePowerSave(true,false,false,0,cam))=="off","CAM flags 0 report power-save off");
    wire::MacPower bpsIdle=cam;bpsIdle.flags=wire::MacPowerSaveEnable;
    check(std::string(wire::firmwarePowerSave(true,false,false,wire::DevicePowerSaveEnable,bpsIdle))=="off",
          "BPS without POWER_MANAGEMENT_ENA (unassociated vif->cfg.ps false) reports off");
    wire::MacPower psOn=cam;psOn.flags=wire::MacPowerSaveEnable|wire::MacPowerManagementEnable;
    check(std::string(wire::firmwarePowerSave(true,false,false,wire::DevicePowerSaveEnable,psOn))=="on",
          "BPS with POWER_MANAGEMENT_ENA and 100 ms timeouts reports on");
    check(std::string(wire::firmwarePowerSave(true,false,false,0,psOn))=="off",
          "CAM device flags disable power-save even if MAC table bit is set");
    wire::MacPower lowLat=psOn;lowLat.txDataTimeout=wire::MacPowerShortTxTimeoutUs;lowLat.rxDataTimeout=wire::MacPowerShortRxTimeoutUs;
    check(std::string(wire::firmwarePowerSave(true,false,false,wire::DevicePowerSaveEnable,lowLat))=="low-latency",
          "short MLD PS timeouts report low-latency");
    wire::MacPower d3Mac=psOn;d3Mac.flags|=wire::MacPowerSkipOverDtim;
    check(std::string(wire::firmwarePowerSave(true,false,false,wire::DevicePowerSaveEnable,d3Mac))=="d3" &&
          std::string(wire::firmwarePowerSave(true,false,false,wire::DevicePowerNoSleepTillD3,cam))=="d3",
          "WoWLAN D3 device or MAC flags report d3");

    // 2. Production ItlMld transitions: attach stopped -> runtime off -> radio
    // off/on -> sleep/wake (bound supplicant) -> restart -> quarantined stop.
    {
        Fixture f;auto &m=f.m;m.enabled=false;m.stackNewState=[](Radio *,int,int){return 0;};
        m.publishPowerSave();
        check(lastStringProperty(m.owner,"FirmwarePowerSave")=="stopped" && countStringProperty(m.owner,"FirmwarePowerSave")==1,
              "attach publishes FirmwarePowerSave=stopped once");
        m.publishPowerSave();
        check(countStringProperty(m.owner,"FirmwarePowerSave")==1,"unchanged mode does not rewrite property");

        check(m.supplicantChannel.bind(&m),"supplicant binds");
        const auto scanReq=scanRequest(m);
        check(m.scanSupplicant(&scanReq)==Error::None && m.enabled,"scan activates runtime");
        check(lastStringProperty(m.owner,"FirmwarePowerSave")=="off" && countStringProperty(m.owner,"FirmwarePowerSave")==2,
              "configureRuntime publishes FirmwarePowerSave=off after CAM power commands");

        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,"owner radio OFF");
        check(lastStringProperty(m.owner,"FirmwarePowerSave")=="stopped","radio OFF publishes stopped");
        m.supplicantChannel.pop();
        check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_ON))==Error::None,"owner radio ON");
        check(lastStringProperty(m.owner,"FirmwarePowerSave")=="off","radio ON restores off");

        check(m.powerDown() && lastStringProperty(m.owner,"FirmwarePowerSave")=="suspended","powerDown publishes suspended");
        m.powerUp();
        check(lastStringProperty(m.owner,"FirmwarePowerSave")=="stopped","bound wake publishes stopped until recovery scan");
        m.supplicantChannel.pop();
        const auto wakeScan=scanRequest(m);
        check(m.scanSupplicant(&wakeScan)==Error::None && lastStringProperty(m.owner,"FirmwarePowerSave")=="off",
              "recovery scan after wake restores off");

        m.station=true;
        check(m.authenticate()==Error::None && lastStringProperty(m.owner,"FirmwarePowerSave")=="off",
              "restartRuntime transitions stopped -> off across firmware reload");

        // Unacknowledged DMA stop on disable reports unknown-quarantined instead of stopped.
        m.trace.events.clear();m.trace.failAt=1;
        check(!m.disable() && m.device.dmaQuarantined() &&
              lastStringProperty(m.owner,"FirmwarePowerSave")=="unknown-quarantined",
              "failed DMA stop publishes unknown-quarantined");
    }
    // 3. Unbound wake with resumeEnable transitions suspended -> stopped -> off.
    {
        Fixture f;auto &m=f.m;m.enabled=false;m.stackNewState=[](Radio *,int,int){return 0;};
        check(m.enable()==Error::None && lastStringProperty(m.owner,"FirmwarePowerSave")=="off","unbound enable sets off");
        check(m.powerDown() && lastStringProperty(m.owner,"FirmwarePowerSave")=="suspended","unbound sleep sets suspended");
        m.powerUp();
        check(m.enabled && lastStringProperty(m.owner,"FirmwarePowerSave")=="off","unbound wake re-enables and sets off");
    }
}
static void driverTopResetProduction() {
    // 1. Active MCC regulatory domain replay + single-generation serialization.
    {
        Fixture f;auto &m=f.m;connected(f);
        std::vector<uint8_t> caReply(28,0),jpDefault(28,0);
        put16(caReply.data()+4,0x4341);caReply[16]=3;put32(caReply.data()+20,1);put32(caReply.data()+24,9);
        put16(jpDefault.data()+4,0x504a);jpDefault[16]=4;put32(jpDefault.data()+20,1);put32(jpDefault.data()+24,9);
        m.device.profiles.push_back(caReply);
        m.queueMcc({caChub,4});ItlMld::watchdogAction(&m,nullptr);
        check(m.mccWork.valid && m.mccWork.applied.mcc==0x4341 && m.mccWork.applied.source==3,"CA/3 applied");
        const uint64_t ownerGen=m.supplicantChannel.generation();
        uint64_t nowMs=10000;
        m.device.profiles={jpDefault,caReply};
        m.trace.events.clear();
        check(executeItlMldTopReset(m,[&]{return nowMs;})==Error::None && m.enabled &&
              m.mccWork.applied.mcc==0x4341 && m.mccWork.applied.source==3,
              "real ItlMld driver TOP reset succeeds and restores CA/3");
        std::vector<const Event *> mccCmds;
        for(const auto &e:m.trace.events)if(isCommand(e,MccUpdate))mccCmds.push_back(&e);
        check(mccCmds.size()==2 && mccCmds[0]->bytes[2]==16 &&
              u16(mccCmds[1]->bytes.data())==0x4341 && mccCmds[1]->bytes[2]==3,
              "driver TOP reset queries GetCurrent and reapplies saved CA/3 regulatory domain");
        check(m.supplicantChannel.generation()==ownerGen+1 && m.supplicantChannel.queued()==1 &&
              m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,
              "driver TOP reset advances exactly one supplicant generation");

        // Second write before supplicant reads RECOVERY returns Busy without skipping a generation.
        check(executeItlMldTopReset(m,[&]{return nowMs;})==Error::Busy &&
              m.supplicantChannel.generation()==ownerGen+1 && m.supplicantChannel.queued()==1,
              "unconsumed RECOVERY event blocks a second write with EBUSY so previous+1 stays intact");
        BSSupplicantRecovery rec={};
        std::memcpy(&rec,m.supplicantChannel.front()->data,sizeof(rec));
        check(rec.previousGeneration==ownerGen,"unread event still names exact owner generation");
    }
    // 2. Bound-but-disabled interface is rejected, CT-kill during reinit enters holdoff,
    // and a fourth refused write does not permanently exhaust automatic recovery.
    {
        Fixture f;auto &m=f.m;idleOwner(f);
        hostClockMs=20000;
        check(!m.enabled && executeItlMldTopReset(m,monotonicMilliseconds)==Error::NotReady && !m.enabled,
              "bound-but-disabled interface refuses manual TOP reset with NotReady (EINVAL)");

        const auto firstScan=scanRequest(m);
        check(m.scanSupplicant(&firstScan)==Error::None && m.enabled,"enable bound owner via scan");
        for(unsigned i=0;i<3;++i) {
            check(executeItlMldTopReset(m,monotonicMilliseconds)==Error::None,"manual reset within 3-per-60s budget");
            m.supplicantChannel.pop();
        }
        // Fourth manual write within 60 s returns Busy without stopping Wi-Fi or latching exhausted_.
        check(executeItlMldTopReset(m,monotonicMilliseconds)==Error::Busy && m.enabled && !m.recoveryBudget.exhausted(),
              "fourth manual write within 60 s returns EBUSY without permanently exhausting lease recovery budget");
        hostClockMs+=61000;
        m.fail(Error::Firmware);
        check(m.restartAfterFault && m.recoveryRequests==4 &&
              m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,
              "real hardware fault after 60 s still recovers automatically");
        m.supplicantChannel.pop();
        const auto recoverScan=scanRequest(m);
        check(m.scanSupplicant(&recoverScan)==Error::None && m.enabled,"recover firmware after fault");

        // Critical-temperature notification raised during runtime reinitialization enters holdoff.
        hostClockMs+=61000;
        m.device.inlineNotification=[&](CommandId id){if(id.opcode==MccUpdate.opcode)m.device.thermal=true;};
        check(executeItlMldTopReset(m,monotonicMilliseconds)==Error::Thermal && !m.enabled &&
              m.thermalHoldoff.blocked(hostClockMs) && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,
              "critical temperature during runtime reinit enters thermal holdoff and publishes THERMAL recovery");
        BSSupplicantRecovery thermalRec={};
        std::memcpy(&thermalRec,m.supplicantChannel.front()->data,sizeof(thermalRec));
        check(thermalRec.reason==BS_SUPPLICANT_RECOVERY_THERMAL,"recovery reason is THERMAL");
        m.device.inlineNotification={};
        hostClockMs=100;
    }
    // 3. Bluetooth restart failure preserves usable Wi-Fi while returning Error::Firmware.
    {
        Fixture f;auto &m=f.m;connected(f);
        m.device.topResetJoint=false;
        uint64_t nowMs=90000;
        check(executeItlMldTopReset(m,[&]{return nowMs;})==Error::Firmware && m.enabled &&
              m.supplicantChannel.queued()==1 && m.supplicantChannel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY,
              "Bluetooth reload failure returns Error::Firmware (EIO) while keeping Wi-Fi enabled and recoverable");
    }
}
// Exercise independent firmware namespaces: a link can acquire its AP station
// after a later link already took a station ID. Both share the MAC and PTK.
static void resourceOwnership() {
    Fixture f;auto &m=f.m;
    MldLink first,second,excess;
    const be201::ResourceLimits limits{3,3,1,5};
    check(m.resources.reserveLink(first,9,1,limits) && m.resources.reserveLink(second,2,0,limits),
          "sparse IEEE IDs fit in firmware slots");
    check(!m.resources.reserveLink(excess,4,1,limits) && !m.resources.reserveLink(excess,2,1,{4,4,1,5}),
          "link reservations obey image limits and uniqueness");
    check(m.resources.reserveStation(second,limits) && m.resources.reserveStation(first,limits),
          "stations are allocated independently of firmware links");
    check(first.fwId==1 && first.stationId==2 && m.resources.byLink(1)==&first && m.resources.byStation(2)==&first,
          "firmware link and station map back to their owner");
    check(!m.resources.byLink(4) && !m.resources.byStation(15),"out-of-table notifications have no owner");
    first.local[0]=2;first.local[5]=23;first.peer[0]=2;first.peer[5]=42;
    m.resources.peer[0]=2;m.resources.peer[5]=99;m.resources.macId=1;m.resources.aid=123;
    check(m.link(first,&f.node,wire::LinkPhase::Add)==Error::None,"create affiliate under parent MAC");
    const auto link=payload<wire::LinkConfiguration>(m.trace.events.back());
    check(link.id==1 && link.mac==1 && link.specLink==9 && link.phy==0xff &&
          !std::memcmp(link.address,first.local,6),"firmware link layout");
    check(m.configureStation(first,&f.node,true)==Error::None,"configure affiliate station");
    const auto sta=payload<wire::StationConfiguration>(m.trace.events.back());
    check(sta.id==2 && sta.linkMask==2 && sta.associationId==123 &&
          !std::memcmp(sta.mldAddress,m.resources.peer,6) && !std::memcmp(sta.linkAddress,first.peer,6),"firmware station layout");
    check(m.configureRates(first,&f.node)==Error::None,"configure affiliate TLC");
    const auto rates=payload<wire::RateConfiguration>(m.trace.events.back());
    check(rates.stationMask==4 && rates.phy==1,"TLC targets its station and PHY");
    check(m.configureStation(second,&f.node,true)==Error::None,"configure other station");
    CcmpKeys firstKeys{m.resources.pairwise,first.groupKeys},secondKeys{m.resources.pairwise,second.groupKeys};
    auto send=[](void *out,const wire::SecurityKey &key){*static_cast<uint32_t *>(out)=key.stationMask;return Error::None;};
    uint8_t material[16]={1};uint32_t mask=0;
    check(firstKeys.install(0,false,material,16,0,0,&mask,send)==Error::None && mask==6 && secondKeys.active(0,false),
          "one pairwise key spans configured stations");
    check(firstKeys.install(1,true,material,16,0,0,&mask,send)==Error::None && mask==4 && !secondKeys.active(1,true),
          "group key belongs to first station");
    ++material[0];
    check(secondKeys.install(1,true,material,16,0,0,&mask,send)==Error::None && mask==2 &&
          !firstKeys.matches(1,true,material,16),"equal GTK indices have independent keys");
    m.resources.firmwareStopped();
    check(!first.added && !first.stationAdded && !second.stationAdded && !m.resources.pairwise.stationMask,
          "firmware reset retires all installed resources");
}
enum class ExitTrial {OmnFailure, BeaconLoss, StationRefusal};

// The c107 v5 report names FW link IDs. All decisions and the subsequent
// watchdog transaction run production code, including callbacks inside REMOVE.
static BeaconLoss misses(ItlMld &m,unsigned fw,unsigned count,unsigned sinceRx,unsigned other,unsigned otherCount) {
    uint8_t report[20]={};
    put32(report,fw);put32(report+4,sinceRx);put32(report+8,count);
    put32(report+12,other);put32(report+16,otherCount);
    return m.beaconNotification({report,sizeof(report)});
}

// Firmware owns the shared PTK PN and BA sequence windows. Recreating
// either resource in the removal command stream would reset that state.
static void checkBeaconRemovalCommands(const Trace &trace) {
    unsigned step=0;
    for(const auto &event:trace.events) {
        if(isCommand(event,SessionProtection)) {
            const auto cmd=payload<wire::SessionProtection>(event);
            check(step++==0 && cmd.action==3 && !cmd.link,"cancel departing setup link protection first");
        } else if(isCommand(event,LinkConfiguration)) {
            const auto cmd=payload<wire::LinkConfiguration>(event);
            if(cmd.action==3)check(step++==7 && !cmd.id,"remove retired link after station");
            else check(step++==1 && !cmd.id && !cmd.active && cmd.modifications==wire::LinkModifyActive,
                       "deactivate only lost link before shared mask changes");
        } else if(isCommand(event,QueueConfiguration)) {
            check((step==2 || step==3) && u32(event.bytes.data()+4)==3 && u32(event.bytes.data()+12)==2,
                  "both TX queues shrink from union to survivor");++step;
        } else if(isCommand(event,SecurityKey)) {
            const auto action=u32(event.bytes.data());
            if(action==2)check(step++==4 && u32(event.bytes.data()+4)==3 && u32(event.bytes.data()+8)==2,
                               "move PTK by MODIFY with survivor station mask");
            else check(action==3 && u32(event.bytes.data()+4)==1 && u32(event.bytes.data()+8)!=0,
                       "retire only lost affiliate group keys");
        } else if(isCommand(event,ba::BaidConfiguration)) {
            check(step++==5 && u32(event.bytes.data()+4)==3 && u32(event.bytes.data()+8)==2,
                  "live BA agreement shrinks before STA_REMOVE");
        } else if(isCommand(event,StationRemove))check(step++==6 && !u32(event.bytes.data()),"remove only lost station");
        else if(isCommand(event,PhyContext))check(step++==8 && !u32(event.bytes.data()),"release lost PHY last");
    }
    check(step==9,"complete firmware removal sequence");
}

// Start with the two-link RSN handshake installed on one firmware station.
// A passive scan and real CCM delivery drive the same gate operations as
// the watchdog. The transport refuses one TLC command after STA_CONFIG.
static void emlsrActivation(Fixture &f,HostIface &iface,const std::vector<uint8_t> &payloadBytes,ExitTrial trial) {
    auto &m=f.m;
    const uint64_t savedClock=hostClockMs;
    hostClockMs=100000;
    const auto &ap=m.ml.info.ap;
    const uint8_t secondBssid[]={2,3,4,5,6,7};
    auto &first=m.ml.info.links[9],&second=m.ml.info.links[0];
    first.frequency=5745;std::memcpy(first.bssid,m.legacyLink.peer,6);
    second.frequency=5180;std::memcpy(second.bssid,secondBssid,6);
    std::memcpy(second.local,m.resources.local,6);second.local[5]^=9;
    auto &request=m.externalAssociation.value;
    request.frequency=first.frequency;request.ssidLength=3;std::memcpy(request.ssid,"lab",3);
    m.nvm.sku=0x1f;m.nvm.txChains=m.nvm.rxChains=3;m.nvm.count=51;
    for(unsigned i=0;i<51;++i){
        const unsigned ch=channelNumbers[i];
        m.nvm.channels[i]=0x0f;
        m.radio.ic_channels[ch].ic_flags=1;m.radio.ic_channels[ch].ic_freq=SupplicantScan::frequency(ch);
    }
    f.node.ni_chan=&m.radio.ic_channels[149];
    m.ml.emlsr=true;
    auto &primary=m.legacyLink.negotiation.chandef;
    primary.band=ht::Band::Ghz5;primary.eht=true;primary.control=149;primary.center=155;primary.width=80;
    m.legacyLink.negotiation.selected=true;
    std::vector<uint8_t> frame[2];
    for(unsigned i=0;i<2;++i){
        const unsigned id=i?0:9;const auto &profile=m.ml.info.links[id];
        auto &bytes=frame[i];bytes.resize(36);bytes[0]=0x80;
        std::memset(bytes.data()+4,255,6);std::memcpy(bytes.data()+10,profile.bssid,6);
        std::memcpy(bytes.data()+16,profile.bssid,6);put16(bytes.data()+32,100);put16(bytes.data()+34,0x11);
        const uint8_t common[]={0,3,'l','a','b',1,3,0x8c,0x98,0xb0,255,16,107,0xb0,1,13,
            ap.address[0],ap.address[1],ap.address[2],ap.address[3],ap.address[4],ap.address[5],
            static_cast<uint8_t>(id),1,0x33,0,0,0};
        bytes.insert(bytes.end(),common,common+sizeof(common));
        vhtBeacon(bytes,0);ehtBeaconElements(bytes);
    }
    auto observe=[&](){
        for(unsigned i=0;i<2;++i){
            const auto &bytes=frame[i];
            const auto *entry=m.roamCandidates.observe({bytes.data(),bytes.size()},i?5180:5745,i?36:149,48,5,
                hostClockMs,true,true,0,BS_SCAN_ML_REPORTER);
            check(entry!=nullptr,"affiliated BSS observed on its own frequency");
        }
    };
    const Bytes ies={frame[1].data()+36,frame[1].size()-36};
    m.selectCapabilities(m.ml.partners[0],ies,36,ht::Band::Ghz5);
    m.ml.partners[0].associate(m.ownCapabilities(),ies);
    check(m.ml.partners[0].peer.eht && m.ml.partners[0].chandef.width==20,"partner response negotiated EHT on MCC-limited channel");
    m.esr.count(false,false,399,hostClockMs);m.serviceEmlsr();
    check(m.esr.reasons==Emlsr::Throughput && !m.scanning,"subthreshold traffic keeps the primary");
    m.esr.count(false,false,1,hostClockMs);
    uint8_t stats[128]={};put32(stats+124,80);m.esr.statistics({stats,sizeof(stats)},0);
    m.serviceEmlsr();
    check(m.scanning && m.esr.survey && m.externalScan.frequencyCount==2,"threshold starts internal scan on both frequencies");
    auto completeSurvey=[&](){m.scanning=m.esr.survey=false;m.esr.select=true;m.esr.scanStart=hostClockMs;};
    observe();completeSurvey();m.serviceEmlsr();
    check(m.esr.reasons==Emlsr::Load && !m.partner.added,"80/20 pair requires more than forty percent external load");
    put32(stats+124,80);m.esr.statistics({stats,sizeof(stats)},0);
    check(m.blockAck.reorder.start(3,7,12,32,0,hostClockMs),"live reorder agreement before activation");
    completeSurvey();
    m.device.reply=[](CommandId id,uint8_t *,size_t &){
        return id.group==RateConfiguration.group && id.opcode==RateConfiguration.opcode?Error::Firmware:Error::None;
    };
    m.serviceEmlsr();m.device.reply={};
    check(m.esr.lastError==static_cast<unsigned>(Error::Firmware) && m.esr.lastExit==Emlsr::EntryFailure &&
          !m.partner.stationAdded && !m.resources.byStation(1) && m.resources.active==512 &&
          m.resources.pairwise.stationMask==1 && m.mlKeys.owners.ptkStationMask==1 &&
          m.mlKeys.owners.link[0].stationMask==0 && m.authorized() && m.blockAck.reorder.forTid(3)->head==12,
          "TLC refusal removes only the new station, PHY and link; primary data and BA survive");
    auto attempt=[&](){
        hostClockMs=std::max(hostClockMs,m.esr.retry)+1;
        m.esr.count(false,false,400,hostClockMs);
        observe();completeSurvey();m.trace.events.clear();m.serviceEmlsr();
    };
    m.device.reply=[](CommandId id,uint8_t *,size_t &){
        return id.group==ba::BaidConfiguration.group && id.opcode==ba::BaidConfiguration.opcode?Error::Firmware:Error::None;
    };
    attempt();m.device.reply={};
    check(m.esr.lastError==static_cast<unsigned>(Error::Firmware) && m.resources.active==512 &&
          m.management.stations()==1 && m.data.stations()==1 && m.mlKeys.owners.ptkStationMask==1 &&
          !m.partner.stationAdded && m.authorized(),"BA refusal rolls back both queues and the acknowledged PTK change");
    attempt();
    check(m.resources.active==513 && m.partner.specId==0 && m.partner.stationId==1 && m.partner.phyId==1 &&
          m.partner.fwId==1 && m.resources.byLink(1)==&m.partner && m.resources.byStation(1)==&m.partner &&
          m.mlKeys.owners.ptkStationMask==3 && m.mlKeys.owners.link[0].stationMask==2 && m.esr.queues==3 &&
          m.esr.baids==8 && m.esr.baStations[3]==3 && m.blockAck.reorder.forTid(3)->head==12,"two active tuples and common resource masks");
    unsigned steps=0;
    for(const auto &event:m.trace.events){
        if(isCommand(event,StationConfiguration)){
            const auto cmd=payload<wire::StationConfiguration>(event);
            check(cmd.id==1 && cmd.linkMask==2 && !std::memcmp(cmd.mldAddress,ap.address,6) &&
                  !std::memcmp(cmd.linkAddress,second.bssid,6),"affiliate station tuple uses MLD and affiliate addresses");
        }
        if(isCommand(event,QueueConfiguration)){
            check(steps<2 && u32(event.bytes.data())==2 && u32(event.bytes.data()+4)==1 &&
                  u32(event.bytes.data()+12)==3,"queue switched by old mask, TID and new mask");++steps;
        }
        if(isCommand(event,SecurityKey) && u32(event.bytes.data())==2){
            check(steps==2 && u32(event.bytes.data()+4)==1 && u32(event.bytes.data()+8)==3 &&
                  u32(event.bytes.data()+12)==0 && u32(event.bytes.data()+16)==0x22,"PTK MODIFY follows both TXQs");++steps;
        }
        if(isCommand(event,ba::BaidConfiguration)){
            check(steps==3 && u32(event.bytes.data()+4)==1 && u32(event.bytes.data()+8)==3 &&
                  u32(event.bytes.data()+12)==3,"BAID MODIFY follows the PTK and names the active TID");++steps;
        }
        if(isCommand(event,LinkConfiguration)){
            const auto cmd=payload<wire::LinkConfiguration>(event);
            if(cmd.active && cmd.modifications==wire::LinkModifyActive){check(steps==4,"ACTIVE follows station resources");++steps;}
        }
    }
    check(steps==5,"both-active firmware command sequence complete");
    auto unicast=rxPacket(f,m,0x42,40,-1,77,false,payloadBytes,0x01000247);
    std::memcpy(unicast.data()+64+4,second.local,6);std::memcpy(unicast.data()+64+10,second.bssid,6);
    const auto previous=iface.input.size();
    check(deliver(m,unicast) && iface.input.size()==previous+1 && m.esr.delivered[0]==1,
          "partner descriptor and link addresses deliver one protected unicast MSDU");
    put32(unicast.data()+12,0x247);std::memcpy(unicast.data()+64+4,m.resources.local,6);
    std::memcpy(unicast.data()+64+10,ap.address,6);
    check(deliver(m,unicast) && iface.input.size()==previous+1,"primary rejects a PTK PN just delivered on partner");
    // A station without STA_FOUND still has a link TA when a BA hole is
    // released. PN validation and MLD address translation happen on delivery.
    auto inferred=rxPacket(f,m,0x42,41,-1,78,false,payloadBytes,0x243);
    std::memcpy(inferred.data()+64+4,second.local,6);std::memcpy(inferred.data()+64+10,second.bssid,6);
    check(deliver(m,inferred) && iface.input.size()==previous+2 && m.esr.delivered[0]==1,
          "on-air partner TA delivers without inventing a firmware station statistic");
    BSMlKey rekey={};rekey.key.lease=m.ml.info.query.lease;rekey.cookie=m.ml.info.query.cookie;
    rekey.linkId=0;rekey.key.action=rekey.key.group=rekey.key.index=1;rekey.key.receivePn=3;
    std::memset(rekey.key.peer,255,6);std::memset(rekey.key.material,21,16);
    check(m.mlKeySupplicant(rekey)==Error::None && m.partner.groupKeys.slots[1].material[0]==21 &&
          m.legacyLink.groupKeys.slots[1].material[0]==10 && m.authorized(),"active partner GTK rotation preserves primary GTK and port");
    auto multicast=rxPacket(f,m,0x42,42,-1,79,false,payloadBytes,0x01000247);
    std::memset(multicast.data()+64+4,255,6);std::memcpy(multicast.data()+64+10,second.bssid,6);
    multicast[64+24+3]=0x60;
    check(deliver(m,multicast) && iface.input.size()==previous+3,"partner multicast advances its own GTK replay floor");
    uint8_t recommend[8]={};put32(recommend,2);
    m.emlsrNotification({5,0xf3},{recommend,sizeof(recommend)},2);m.serviceEmlsr();
    check(m.resources.active==513,"firmware entry recommendation is informational");
    put32(recommend,0);m.emlsrNotification({5,0xf3},{recommend,sizeof(recommend)},2);m.serviceEmlsr();
    check(m.resources.active==512 && m.resources.pairwise.stationMask==1 && m.esr.lastExit==Emlsr::FirmwareLeave &&
          m.mlKeys.owners.link[0].stationMask==0 && m.authorized(),"firmware leave shrinks masks without closing port");
    m.serviceEmlsr();check(m.esr.reasons==Emlsr::Prevention,"repeat entry waits for prevention deadline");
    attempt();
    check(m.resources.active==513 && deliver(m,multicast) && iface.input.size()==previous+3 &&
          m.partner.groupKeys.slots[1].receive[0]==79,"dormant GTK replay floor survives station reallocation");
    if(trial!=ExitTrial::OmnFailure) {
        const auto generation=m.supplicantChannel.generation();
        const auto linkReports=m.owner.links.size();
        check(m.beaconNotification({nullptr,0})==BeaconLoss::Malformed &&
              misses(m,4,15,10,1,0)==BeaconLoss::Unrelated,"unknown FW link and truncated missed-beacon notification");
        misses(m,0,15,10,255,0);misses(m,0,15,10,0,0);misses(m,0,14,10,1,0);
        check(!m.esr.missed && misses(m,0,19,5,1,0)==BeaconLoss::Connected &&
              misses(m,0,19,6,1,0)==BeaconLoss::Lost,"invalid or duplicate second ID, 14 misses and long-loss boundaries");
        misses(m,0,5,5,1,4);
        check(!m.esr.missed,"four misses on the other link leave the active set intact");
        misses(m,0,5,5,1,5);m.serviceEmlsr();
        check(m.resources.active==512 && m.resources.primaryLink==9 && m.authorized(),"symmetric loss retains the primary");
        attempt();
        m.esr.reported(0,0,7);m.esr.reported(0,9,8);
        misses(m,1,10,10,0,0);
        check(!m.esr.missed,"changed BSS parameters need eleven misses");
        misses(m,1,11,10,0,0);m.serviceEmlsr();
        check(m.resources.active==512 && m.mlKeys.owners.ptkStationMask==1 && m.authorized(),
              "other affiliate reports changed BSS parameters and the sick secondary leaves");
        attempt();
        const auto ptkGeneration=m.mlKeys.owners.ptkGeneration;
        const auto survivorKeys=m.mlKeys.owners.link[0];
        m.resources.qosSequence=37;
        const auto qosSequence=m.resources.qosSequence;
        const auto igtkPn=m.partner.integrityKeys.replay(4),bigtkPn=m.partner.integrityKeys.replay(6);
        auto last=rxPacket(f,m,0x42,45,-1,80,false,payloadBytes,0x247);
        check(deliver(m,last) && m.resources.pairwise.slots[0].receive[0]==80,"primary delivers protected traffic before its beacons stop");
        const auto lastPayload=hostClockMs;
        hostClockMs+=1536; // 15 beacon intervals of 100 TU.
        misses(m,0,15,10,1,0);
        const auto indication=hostClockMs;
        hostClockMs+=10;
        m.armWatchdog();
        check(m.esr.missed && m.esr.survivor==0 && m.watchdogClock.delay==0 &&
              misses(m,0,19,6,1,0)==BeaconLoss::Unrelated &&
              misses(m,1,19,6,0,0)==BeaconLoss::Lost && m.resources.active==513 &&
              m.esr.beaconExit.indicationMs==indication,"first qualifying report schedules one exit and preserves independent survivor loss");
        bool late=false;
        m.device.inlineNotification=[&](CommandId cmd){
            if(cmd.group==StationRemove.group && cmd.opcode==StationRemove.opcode)
                late=misses(m,0,19,6,1,0)==BeaconLoss::Unrelated;
        };
        if(trial==ExitTrial::StationRefusal)
            m.device.reply=[](CommandId cmd,uint8_t *,size_t &){
                return cmd.group==StationRemove.group && cmd.opcode==StationRemove.opcode?Error::Firmware:Error::None;
            };
        // The TX report for the last submitted descriptor arrives during
        // the drain. Firmware must still own both stations at completion.
        const auto pump=m.device.pumpNotification;
        m.data.inFlight=1;
        m.device.pumpNotification=[&](){
            if(m.data.pending()){
                check(m.trace.events.empty() && m.resources.active==513,"outstanding TX completes before firmware removal");
                m.data.inFlight=0;
            }
            pump();
        };
        m.sessionRequested=true;
        m.trace.events.clear();m.serviceEmlsr();
        m.device.pumpNotification=pump;
        m.device.inlineNotification={};m.device.reply={};
        check(late,"late report inside firmware station removal is cancelled");
        if(trial==ExitTrial::StationRefusal) {
            check(!m.authorized() && !m.enabled && m.supplicantChannel.generation()!=generation &&
                  !m.esr.beaconExit.removedMs,"refused station removal takes controlled recovery");
            hostClockMs=savedClock;return;
        }
        checkBeaconRemovalCommands(m.trace);
        check(m.resources.active==1 && m.resources.primaryLink==0 && m.resources.associationLink==9 &&
              m.resources.accepted==513 && !m.resources.byStation(0) && !m.resources.byLink(0) &&
              m.resources.byStation(1)==&m.legacyLink && m.resources.byLink(1)==&m.legacyLink &&
              m.management.stations()==2 && m.data.stations()==2 && m.esr.baStations[3]==2 &&
              m.blockAck.reorder.forTid(3)->head==12 && m.resources.qosSequence==qosSequence,
              "survivor adopts both namespaces with the same TX and BA sequence spaces");
        check(m.authorized() && f.node.ni_port_valid && m.owner.links.size()==linkReports &&
              m.supplicantChannel.generation()==generation && m.mlKeys.owners.ptkGeneration==ptkGeneration &&
              !std::memcmp(&m.mlKeys.owners.link[0],&survivorKeys,sizeof(survivorKeys)) &&
              m.legacyLink.groupKeys.slots[1].receive[0]==79 && m.legacyLink.integrityKeys.active(4) &&
              m.legacyLink.integrityKeys.active(6) && m.legacyLink.integrityKeys.replay(4)==igtkPn &&
              m.legacyLink.integrityKeys.replay(6)==bigtkPn,"survivor retains port, epoch, PTK and group keys");
        const auto before=iface.input.size();
        auto replay=rxPacket(f,m,0x42,46,-1,80,false,payloadBytes,0x01000247);
        check(deliver(m,replay) && deliver(m,multicast) && iface.input.size()==before &&
              !m.esr.beaconExit.survivorPayloadMs,"unicast and group replays cannot mark traffic recovery");
        hostClockMs+=100;
        auto next=rxPacket(f,m,0x42,47,-1,81,false,payloadBytes,0x01000247);
        std::memcpy(next.data()+68,second.local,6);
        check(deliver(m,next) && iface.input.size()==before+1 && m.resources.pairwise.slots[0].receive[0]==81 &&
              m.esr.beaconExit.survivorPayloadMs==hostClockMs && m.esr.beaconExit.indicationMs==indication &&
              m.esr.beaconExit.payloadMs==lastPayload && misses(m,0,19,6,1,0)==BeaconLoss::Unrelated,
              "only delivered protected data advances the survivor timestamp and common PN after promotion");
        auto reply=iface.input.back();
        std::memcpy(reply.data()+6,m.resources.local,6);
        uint8_t tx[80]={};
        check(SupplicantData::transmit({reply.data(),reply.size()},m.resources.local,m.resources.peer,
              m.resources.qosSequence,m.externalSecurity,m.keys,tx,sizeof(tx),0)>0 &&
              tx[1]==0x41 && (u16(tx+22)>>4)==qosSequence && !std::memcmp(tx+4,ap.address,6) &&
              m.data.stations()==2,"protected uplink retains MLD identity and TID sequence on the survivor queue");
        hostClockMs=savedClock;return;
    }
#ifdef BS_SUPPLICANT_CAP_ML_RECONFIG
    const unsigned ptk=m.mlKeys.owners.ptkGeneration;
    // A v1 BT activity pulse and idle can share one RX dispatch before the
    // gate runs. Only a 2.4 GHz member makes that pulse an EMLSR exit.
    uint8_t bt[12]={};bt[11]=1;
    m.bluetoothProfile({bt,sizeof(bt)});check(!m.btLeave,"5+5 GHz ignores coex for link selection");
    bt[11]=0;m.bluetoothProfile({bt,sizeof(bt)});
    m.partner.negotiation.chandef.band=ht::Band::Ghz24;
    bt[11]=1;m.bluetoothProfile({bt,sizeof(bt)});bt[11]=0;m.bluetoothProfile({bt,sizeof(bt)});
    m.serviceEmlsr();
    check(m.esr.lastExit==Emlsr::Bluetooth && m.resources.active==512 && m.authorized() &&
          !m.esr.retry && m.ml.info.accepted==513,"brief BT event keeps the 5 GHz primary and idle allows ordinary selection");
    attempt();
    const uint8_t csa[]={37,3,1,44,2};
    m.observeMlSwitch({csa,sizeof(csa)},36,m.partner);
    m.serviceEmlsr();
    bool blockedTx=false;
    for(const auto &event:m.trace.events)if(isCommand(event,LinkConfiguration)) {
        const auto cmd=payload<wire::LinkConfiguration>(event);
        if(cmd.id==1 && cmd.blockTx && !cmd.active)blockedTx=true;
    }
    check(blockedTx && m.resources.active==512 && m.ml.info.accepted==513 && m.authorized(),
          "quiet CSA blocks the moving PHY and preserves the survivor");
    attempt();
    for(unsigned i=0;i<51;++i)if(channelNumbers[i]>=149)m.nvm.channels[i]|=ht::ChannelWidth80;
    m.radio.ic_channels[36].ic_flags=0;
    check(m.applyMlRegulatory() && m.ml.regulatory==1 && m.resources.active==512 &&
          m.ml.info.accepted==513 && m.authorized(),"MCC invalidates just the prohibited affiliate");
    m.radio.ic_channels[149].ic_flags=0;
    check(!m.applyMlRegulatory(),"MCC without a legal survivor requires regulatory disconnect");
    m.radio.ic_channels[149].ic_flags=m.radio.ic_channels[36].ic_flags=1;
    check(m.applyMlRegulatory() && !m.ml.regulatory,"new MCC permits reconsideration");
    attempt();

    m.ml.reconfig=m.ml.peerSetup=true;
    uint8_t notice[]={255,11,107,2,0,1,0,5,0x40,0,3,3,0};
    auto transmitter=frame[0];
    std::vector<uint8_t> profile={83,2,1,0,85,1,3};
    profile.insert(profile.end(),notice,notice+sizeof(notice));
    transmitter.insert(transmitter.end(),{71,static_cast<uint8_t>(3+profile.size()),3,0,static_cast<uint8_t>(profile.size())});
    transmitter.insert(transmitter.end(),profile.begin(),profile.end());
    uint8_t target[6];std::memcpy(target,transmitter.data()+16,6);
    unsigned matches=0;
    auto noticeFromProfile=[&](Bytes raw){if(m.ml.announcement(raw,hostClockMs,100))++matches;};
    m.multipleBssid.associatedProfile({transmitter.data(),transmitter.size()},3,target,noticeFromProfile);
    target[5]=(target[5]&0xf8)|((target[5]+3)&7);
    m.multipleBssid.associatedProfile({transmitter.data(),transmitter.size()},3,target,noticeFromProfile);
    check(matches==1 && m.ml.removing==1,"nontransmitted affiliate consumes only its own removal profile");
    check(m.ml.announcement({notice,sizeof(notice)},hostClockMs,100) && m.ml.removeAt==hostClockMs+205 &&
          m.ml.info.accepted==513,"three intervals remove at the second TBTT after the announcing beacon");
    const uint8_t cancel[]={255,4,107,2,0,1};
    check(m.ml.announcement({cancel,sizeof(cancel)},hostClockMs,100) && !m.ml.removing,"AP cancels removal");
    notice[11]=1;
    check(m.ml.announcement({notice,sizeof(notice)},hostClockMs,100) && m.ml.removeAt==hostClockMs &&
          m.serviceMlRemoval(m.ml.removing,true) && m.ml.info.accepted==512 && m.ml.removed==1 &&
          !m.mlKeys.owners.link[0].indices && m.mlKeys.owners.ptkGeneration==ptk && m.authorized(),
          "AP removal revokes only the affiliate setup and group keys");
    BSMlRestore restore={};restore.query=m.ml.info.query;restore.frequency=5180;
    std::memcpy(restore.bssid,second.bssid,6);
    m.radio.ic_sup_rates[IEEE80211_MODE_11A]={3,{0x8c,0x98,0xb0}};
    ++restore.query.cookie;
    check(m.restoreMlLink(restore)==Error::Invalid,"stale association cannot initiate protected setup");
    --restore.query.cookie;
    observe();
    check(m.restoreMlLink(restore)==Error::None && m.ml.adding==0,"restored BSS starts setup on surviving link");
    const auto &out=m.trace.events.back().bytes;
    check(out.size()>50 && out[1]==0x40 && out[24]==37 && out[25]==11 &&
          out[26]==m.ml.token && !std::memcmp(out.data()+4,ap.address,6) && out[27]==255 &&
          out[29]==107 && (out[30]&7)==2,"protected request addresses the AP MLD and carries a reconfiguration MLE");
    std::vector<uint8_t> answer(33);
    answer[0]=0xd0;answer[24]=37;answer[25]=12;answer[26]=m.ml.token;answer[27]=1;
    answer[31]=1;answer[32]=0; // opaque to mac80211; hostap owns the KDE parser
    std::vector<uint8_t> basic={107,0xb0,1,13,0,0,0,0,0,0,9,1,0x33,0,0,0x20,
                                0,13,0x30,0,7,0,0,0,0,0,0,1,0,0,0};
    std::memcpy(basic.data()+4,ap.address,6);std::memcpy(basic.data()+21,second.bssid,6);
    answer.push_back(255);answer.push_back(static_cast<uint8_t>(basic.size()));
    answer.insert(answer.end(),basic.begin(),basic.end());
    vhtBeacon(answer,0);ehtBeaconElements(answer);
    const Bytes reply={answer.data(),answer.size()};
    m.setupResponse(reply,9,false);
    answer[26]++;m.setupResponse(reply,9,true);answer[26]--;
    check(m.ml.info.accepted==512 && m.ml.adding==0,"unprotected and wrong-dialog responses leave setup pending");
    m.setupResponse(reply,9,true);
    check(!m.esr.lost && m.ml.info.accepted==513 && m.ml.awaitingKeys==1 &&
          m.resources.active==512 && m.authorized(),"response accepts the profile while data stays on the keyed survivor");
    m.ml.setupTx=false; // firmware reclaims the submitted management descriptor
    auto restored=rekey;
    for(unsigned idx:{1U,4U,6U}) {
        restored.key.index=idx;
        std::memset(restored.key.material,idx==1?21:32+idx,16);
        check(m.mlKeySupplicant(restored)==Error::None && m.authorized() && m.mlKeys.owners.ptkGeneration==ptk,
              "per-link group install preserves the survivor controlled port and PTK generation");
        check((idx==6)==!m.ml.awaitingKeys,"all negotiated key classes precede restored affiliate activation");
    }
    attempt();
    check(m.resources.active==513 && m.partner.groupKeys.slots[1].receive[0]==79 &&
          deliver(m,multicast) && iface.input.size()==previous+3,
          "restored same-material GTK rejects pre-removal replay");
#endif
    uint8_t failure[12]={};put32(failure,1);put32(failure+4,1);put32(failure+8,2);
    m.emlsrNotification({3,0xf7},{failure,sizeof(failure)},1);m.serviceEmlsr();
    check(m.resources.active==1 && m.resources.primaryLink==0 && m.resources.associationLink==9 &&
          m.legacyLink.stationId==1 && m.mlKeys.owners.ptkStationMask==2 && m.mlKeys.owners.link[0].stationMask==2 &&
          !m.mlKeys.owners.link[9].stationMask && m.authorized(),"failed OMN entry keeps the FW-designated surviving affiliate");
#ifdef BS_SUPPLICANT_CAP_ML_RECONFIG
    hostClockMs+=600000;
    const unsigned retiring=m.legacyLink.fwId;
    bool lateIgnored=false;
    m.sessionRequested=true;
    m.device.inlineNotification=[&](CommandId id) {
        if(id.group!=LinkConfiguration.group || id.opcode!=LinkConfiguration.opcode)return;
        const auto cfg=payload<wire::LinkConfiguration>(m.trace.events.back());
        if(cfg.id==retiring && cfg.modifications==wire::LinkModifyActive && !cfg.active)
            lateIgnored=!m.sessionRequested && misses(m,retiring,19,6,m.partner.fwId,0)==BeaconLoss::Unrelated;
    };
    check(m.serviceMlRemoval(1,false) && m.resources.active==512 && m.authorized() &&
          m.ml.info.accepted==513 && m.mlKeys.owners.ptkGeneration==ptk,
          "loss of sole active chandef moves to the accepted survivor after scan-cache expiry");
    m.device.inlineNotification={};
    check(lateIgnored,"late beacon loss during the single-active handoff cannot disconnect the survivor");
    check(m.serviceMlRemoval(512,false) && m.resources.active==1 && m.authorized(),
          "both software link bindings survive repeated firmware ID migration");
#endif
    hostClockMs=savedClock;
}

// Drive the same c107 setup operations as authentication and association on
// a sparse IEEE link. Only that link may receive a PHY, AP STA or TX queues.
static void mlFirmwareAssociation(ExitTrial trial,void (*afterKeys)(ItlMld &,unsigned)=nullptr,unsigned edge=0) {
    Fixture f(true);auto &m=f.m;
    const BSMlPeer ap={{2,8,7,6,5,4},9,0};
    m.ml.select(ap,m.resources.local);
    check(m.authenticate()==Error::None,"prepare association link on firmware");
    unsigned phys=0,stations=0;
    for(const auto &event:m.trace.events) {
        if(isCommand(event,PhyContext))++phys;
        if(isCommand(event,LinkConfiguration)) {
            const auto cmd=payload<wire::LinkConfiguration>(event);
            if(cmd.action!=3)check(cmd.specLink==9 && cmd.id==m.legacyLink.fwId,
                                  "IEEE and firmware link namespaces stay distinct");
        }
        if(isCommand(event,StationConfiguration)) {
            const auto sta=payload<wire::StationConfiguration>(event);++stations;
            check(sta.linkMask==m.legacyLink.linkBit() && !std::memcmp(sta.mldAddress,ap.address,6) &&
                  !std::memcmp(sta.linkAddress,f.node.ni_bssid,6),"AP station carries both identities");
        }
    }
    m.ml.info.requested=m.ml.info.accepted=(1U<<9)|1;
    m.ml.mediumSync=0x10ac;m.ml.transitionTimeout=10;
    m.trace.events.clear();
    check(m.associate()==Error::None,"commit accepted affiliates");
    for(const auto &event:m.trace.events) {
        if(isCommand(event,PhyContext))++phys;
        if(isCommand(event,StationConfiguration)) {
            const auto sta=payload<wire::StationConfiguration>(event);
            check(sta.associationId==0x123 && !std::memcmp(sta.mldAddress,ap.address,6),
                  "associated AP MLD station retains the outer AID");
        }
        if(isCommand(event,MacConfiguration)) {
            const auto mac=payload<wire::MacConfiguration>(event);
            check(mac.esrTimeout==10 && mac.mediumSync==0x10ac && mac.associationId==0x123,
                  "MAC receives AP MLD timeout encoding, medium sync and AID");
        }
    }
    check(phys==1 && stations==1 && m.resources.active==512 && m.resources.accepted==513 &&
          m.resources.pairwise.stationMask==m.legacyLink.stationBit(),"accepted inactive partner owns no radio or station");
    BSSupplicantPort open={};open.authorized=1;
    check(m.portSupplicant(open)!=Error::None && !m.authorized(),"ML controlled port stays closed");
#ifdef BS_SUPPLICANT_CAP_ML_KEYS
    check(m.supplicantChannel.bind(&m),"ML service owns the channel");
    m.externalAssociation.connected=true;m.externalAssociation.value.frequency=5180;
    m.externalSecurity.associate(ap.address,true,&m.legacyLink.integrityKeys);
    m.externalSecurity.mlKeysReady(false);
    auto &query=m.ml.info.query;query.cookie=42;query.lease.generation=m.supplicantChannel.generation();
    m.device.pumpNotification=[&](){
        if(m.keyFence.pending() && !m.trace.events.empty() && isCommand(m.trace.events.back(),RxQueueSync)){
            uint8_t marker[12]={};put32(marker,8);put32(marker+8,u32(m.keyFence.command().data+16));
            check(m.keyFence.complete({marker,sizeof(marker)}),"firmware echoes active key fence");
        }
    };
    auto request=[&](int link,unsigned index,uint8_t value){
        BSMlKey r={};r.key.lease=query.lease;r.cookie=query.cookie;r.linkId=link;
        r.key.action=1;r.key.index=index;r.key.group=link>=0;r.key.receivePn=3;
        if(r.key.group)std::memset(r.key.peer,255,6);else std::memcpy(r.key.peer,ap.address,6);
        std::memset(r.key.material,value,16);return r;
    };
    auto install=[&](int link,unsigned index,uint8_t value,unsigned commands){
        auto r=request(link,index,value);m.trace.events.clear();
        check(m.mlKeySupplicant(r)==Error::None,"scoped key mutation succeeds");
        unsigned count=0;
        for(const auto &event:m.trace.events)if(isCommand(event,SecurityKey)){
            const auto cmd=payload<wire::SecurityKey>(event);++count;
            check(cmd.stationMask==m.legacyLink.stationBit() && cmd.id==index &&
                cmd.flags==(link<0?0x22U:index==4?0x6aU:0x4aU),"key class targets the actual firmware station");
            if(cmd.action==1)check(!std::memcmp(cmd.material,r.key.material,16),"firmware receives the selected owner's key");
        }
        check(count==commands,"only active key mutations program firmware");
    };
    auto stale=request(-1,0,1);stale.cookie--;
    check(m.mlKeySupplicant(stale)==Error::Invalid && m.mlKeySupplicant(request(1,1,3))==Error::Invalid &&
          m.mlKeySupplicant(request(1,6,1))==Error::Invalid,"association cookie and accepted link map");
    auto wrong=request(-1,0,1);std::memcpy(wrong.key.peer,f.node.ni_bssid,6);
    check(m.mlKeySupplicant(wrong)==Error::Invalid,"MLD PTK rejects the link BSSID");
    install(-1,0,1,1);install(9,1,2,1);install(9,4,3,1);install(9,6,4,1);
    install(0,1,5,0);install(0,6,7,0);
    check(m.portSupplicant(open)==Error::NotReady && !m.authorized(),"missing dormant IGTK blocks port opening");
    install(0,4,6,0);
    check(!m.authorized() && m.portSupplicant(open)==Error::None && m.authorized() && f.node.ni_port_valid,
          "handshake completion opens port after both accepted links have keys");
    const auto &owners=m.mlKeys.owners;
    check(owners.ptkGeneration==1 && owners.ptkStationMask==m.legacyLink.stationBit() &&
          owners.link[9].stationMask==owners.ptkStationMask && !owners.link[0].stationMask &&
          owners.link[9].indices==0x52 && owners.link[0].indices==0x52,
          "same GTK, IGTK and BIGTK indices have independent active and dormant owners");
    HostIface iface;HostNetStat stats;m.radio.ic_if.iface=&iface;m.radio.ic_if.netStat=&stats;iface.driverInput=&stats.inputPackets;
    const std::vector<uint8_t> ip={0xaa,0xaa,3,0,0,0,8,0,0x45};
    auto down=rxPacket(f,m,0x42,1,-1,4,false,ip,0x247);
    std::memcpy(down.data()+64+10,ap.address,6);
    check(deliver(m,down) && iface.input.size()==1,"translated MLD unicast delivers protected data");
    uint8_t up[80]={};
    check(SupplicantData::transmit({iface.input[0].data(),iface.input[0].size()},m.resources.local,m.resources.peer,2,
          m.externalSecurity,m.keys,up,sizeof(up))==0,"outgoing MSDU must have the local MLD source");
    std::memcpy(iface.input[0].data()+6,m.resources.local,6);
    check(SupplicantData::transmit({iface.input[0].data(),iface.input[0].size()},m.resources.local,m.resources.peer,2,
          m.externalSecurity,m.keys,up,sizeof(up)) && up[1]==0x41 && !std::memcmp(up+4,ap.address,6),
          "protected uplink addresses the AP MLD");
    install(9,1,2,0);install(0,4,6,0);
    uint64_t floor=0;auto dormant=request(0,1,5);dormant.key.receivePn=0;
    check(m.mlKeySupplicant(dormant)==Error::None && m.mlKeys.staged(0,1,floor) &&
          !std::memcmp(m.mlKeys.staged(0,1,floor),dormant.key.material,16) && floor==3 &&
          !m.mlKeys.staged(9,1,floor),"staged duplicate retains its secret and replay floor solely under partner ID");
    install(0,1,9,0);install(9,1,10,2);
    auto group=rxPacket(f,m,0x42,2,-1,4,false,ip,0x247);
    std::memset(group.data()+64+4,255,6);group[64+24+3]=0x60;
    check(deliver(m,group) && iface.input.size()==2 && deliver(m,group) && iface.input.size()==2,
          "rotated active GTK delivers once and rejects replay");
    check(owners.ptkGeneration==1 && owners.link[0].generation[0]==2 && owners.link[9].generation[0]==2 &&
          owners.link[0].generation[1]==1,"group rekey preserves MLD PTK and independent counters");
    install(-1,0,11,2);install(9,4,12,2);install(9,6,13,2);
    check(owners.ptkGeneration==2 && m.authorized() && m.legacyLink.integrityKeys.active(4) &&
          m.legacyLink.integrityKeys.active(6),"PTK and management rekey retain authorization");
    if(afterKeys){afterKeys(m,edge);return;}
    auto remove=request(0,4,0);remove.key.action=0;remove.key.receivePn=0;
    check(m.mlKeySupplicant(remove)==Error::None && !m.authorized() && m.legacyLink.integrityKeys.active(4) &&
          m.mlKeySupplicant(request(0,4,6))==Error::Invalid,"dormant removal closes traffic and keeps replay tombstone");
    install(0,4,20,0);
    check(m.portSupplicant(open)==Error::None && m.authorized(),"fresh staged key permits a new authorization");
    emlsrActivation(f,iface,ip,trial);
    if(trial!=ExitTrial::StationRefusal) {
        m.trace.failAt=m.trace.events.size()+1;
        check(m.mlKeySupplicant(request(0,1,30))!=Error::None && !m.authorized(),"ambiguous firmware replacement closes port");
    }
    m.radio.ic_if.iface=nullptr;m.radio.ic_if.netStat=nullptr;
#endif
}
// All three operations interrupt a keyed MLD with deferred work. The
// recovery lease must start fresh even if the AP replies after the stop.
static void mlPowerTransitions() {
    for(unsigned edge=0;edge<3;++edge) {
        mlFirmwareAssociation(ExitTrial::OmnFailure,[](ItlMld &m,unsigned operation) {
            m.ml.reconfig=m.ml.peerSetup=true;m.ml.adding=0;m.ml.responseBy=hostClockMs+100;
            m.ml.removing=512;m.ml.removeAt=hostClockMs+200;m.esr.select=m.esr.survey=m.btActive=true;
            m.scanning=true;m.scanTicks=1;
            const auto epoch=m.supplicantChannel.generation();
            if(operation==0) {
                check(m.powerDown() && !m.enabled && m.sleeping,"standby quiesces the MLD before PCI D3");
                check(!m.supplicantChannel.queued(),"no old setup event on the sleeping lease");
                m.powerUp();
            } else if(operation==1) {
                check(m.radioSupplicant(radioRequest(m,BS_SUPPLICANT_RADIO_INTENT_OFF))==Error::None,
                      "radio OFF interrupts an MLD exchange");
            } else {
                check(executeItlMldTopReset(m,monotonicMilliseconds)==Error::None &&
                      m.device.topResetExecutions==1 && m.mccWork.valid,"TOP reset restarts firmware and reapplies MCC");
            }
            const auto *event=m.supplicantChannel.front();
            check(!m.ml.selected && !m.ml.removing && !m.ml.responseBy && !m.scanning && !m.esr.survey &&
                  !m.esr.select && !m.btActive && !m.resources.accepted && !m.mlKeys.owners.ptkStationMask &&
                  m.supplicantChannel.generation()==epoch+1 && event &&
                  event->kind==(operation==1?BS_SUPPLICANT_EVENT_RADIO_OFF:BS_SUPPLICANT_EVENT_RECOVERY),
                  "shutdown releases all affiliate work, active masks and keys and delivers one new epoch");
        },edge);
    }
}
// A refused MAC power command or a malformed matching AP response makes
// the setup indeterminate. Neither path may publish a successful addition.
static void mlRemovalFaults() {
    for(unsigned edge=0;edge<3;++edge)mlFirmwareAssociation(ExitTrial::OmnFailure,[](ItlMld &m,unsigned fault) {
        const auto generation=m.supplicantChannel.generation();
        m.ml.reconfig=m.ml.peerSetup=true;
        m.externalAuth.chosen=true;
        if(!fault) {
            m.ml.removing=1;m.ml.removeAt=hostClockMs;m.powerConfigured=true;
            m.device.reply=[](CommandId id,uint8_t *,size_t &) {
                return id.group==MacPowerTable.group && id.opcode==MacPowerTable.opcode?Error::Firmware:Error::None;
            };
        } else {
            check(m.serviceMlRemoval(1,true),"remove inactive affiliate before failed restore");
            m.ml.adding=0;m.ml.responseBy=hostClockMs+100;
            if(fault==1) {
                uint8_t truncated[32]={};truncated[26]=m.ml.token;truncated[27]=1;truncated[31]=7;
                m.setupResponse({truncated,sizeof(truncated)},9,true);
                check(m.esr.lost && m.ml.info.accepted==512,"truncated group key field cannot restore setup");
            } else hostClockMs+=101;
        }
        ItlMld::watchdogAction(&m,nullptr);
        const auto *event=m.supplicantChannel.front();
        check(!m.authorized() && !m.ml.selected && m.supplicantChannel.generation()==generation+1 &&
              event && event->kind==BS_SUPPLICANT_EVENT_DISCONNECTED,
              "refusal, contradictory response or missing response ends the uncertain association");
    },edge);
}
int main() {
    mlRemovalFaults();mlPowerTransitions();
    for(auto trial:{ExitTrial::OmnFailure,ExitTrial::BeaconLoss,ExitTrial::StationRefusal})mlFirmwareAssociation(trial);
    multiLinkDiscovery();directedMlResponse();resourceOwnership();roamTeardown();connectedScanSelection();multipleBssidSelection();roamInPlace();roamFallback();connectedScan();htNegotiation();vht160Negotiation();heNegotiation();ehtNegotiation();sixGhzNode();linkHooks();qosDataDelivery();
    normalPhases();sessionRearm();authBudget();channelSixLegacy();authenticationFailures();associationFailures();restartSequence();biosRuntimePolicy();
    mccStartupAndRefresh();deferredMcc();regulatoryLoss();duplicateChub();inPlaceRefresh();sixGhzSplitScan();synchronousMccUnwind();
    idleKeyClear();radioOffStates();radioOnAndCycles();radioPendingPolicy();radioFailures();apLossRescan();sleepPower();topResetAbandonBoundaries();attachFirmwareRetries();watchdogCadence();firmwarePowerSaveTelemetry();
    driverTopResetProduction();
    std::printf("PASS LinkSequenceTests checks=%u\n",checks);
}
#endif
#endif
