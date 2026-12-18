// SPDX-License-Identifier: BSD-3-Clause
// Firmware/IOKit boundary for an actual upstream RSN/backend exchange. The
// authentication, association, EAPOL, key owner, authorization and data helpers
// below are the same classes compiled into the kext; this is not an IOKit test.
#include "Wpa2TestBridge.h"
#include "DriverConnection.h"
#include "SupplicantChannel.hpp"
#include "SupplicantAuth.hpp"
#include "SupplicantAssociation.hpp"
#include "SupplicantEapol.hpp"
#include "SupplicantData.hpp"
#include "SupplicantDisconnect.hpp"
#include "SupplicantManagement.hpp"
#include "SupplicantRecovery.hpp"
#include "SupplicantScan.hpp"
#include "Thermal.hpp"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <time.h>
#ifdef BIGSURF_PROCESS_TEST
#include <unistd.h>
#endif
using namespace bigsurf;
namespace {
const uint8_t own[]={2,3,4,5,6,7},peer[]={2,20,21,22,23,24},rates[]={0x8c,0x98,0xb0};
constexpr SupplicantScan::Channel channels[]={{1,false},{36,false},{52,true}};
int owner;
SupplicantChannel channel;
SupplicantAuth auth;
SupplicantAssociation association;
SupplicantEapol eapol;
CcmpKeys::Bank pairwiseKeys, groupKeys;
CcmpKeys keys{pairwiseKeys,groupKeys};
IntegrityKeys integrity;
SupplicantManagement management;
SupplicantSecurity security;
SupplicantData data;
RxKeyFence fence;
RecoveryBudget recovery;
ThermalHoldoff thermalHoldoff;
uint64_t thermalEntered;
bool thermalReleasePending;
uint64_t nowMilliseconds() {
    timespec now={};if(clock_gettime(CLOCK_MONOTONIC,&now))std::abort();
    return uint64_t(now.tv_sec)*1000+uint64_t(now.tv_nsec)/1000000;
}
bool thermalReady() {
    const auto now=nowMilliseconds();if(thermalHoldoff.blocked(now))return false;
    if(thermalReleasePending) {
        std::fprintf(stderr,"TEST_THERMAL_RESUME elapsed_ms=%llu\n",static_cast<unsigned long long>(now-thermalEntered));
        thermalReleasePending=false;
    }
    return true;
}
bool faultInjected;
unsigned txCount,keyCommands,lastTxKeyCommands,fault;
uint8_t lastTx[BS_SUPPLICANT_MAX_EAPOL];size_t lastLength;int lastEncrypted;
uint16_t sequence;
bool accepts(const BSSupplicantRequest &lease){return channel.accepts(&owner,lease);}
void status(BSDriverConnection *c) {
    c->status={1,sizeof(c->status),channel.generation(),127,channel.bound()?1U:0U,security.authorized(keys)?1U:0U,channel.queued()};
    c->status.capabilities|=BS_SUPPLICANT_CAP_RECOVERY|BS_SUPPLICANT_CAP_SCAN_REQUEST|BS_SUPPLICANT_CAP_THERMAL_RECOVERY;
#ifdef BIGSURF_PMF_TEST
    c->status.capabilities|=BS_SUPPLICANT_CAP_PMF;
#endif
}
Error commit(void *,const SupplicantAssociation::Negotiated &){
    security.associate(peer,true,association.request().security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF?&integrity:nullptr);return Error::None;
}
Error firmware(void *,const wire::SecurityKey &) {++keyCommands;return fault==1?Error::Firmware:Error::None;}
Error before(void *) {return fence.begin()?Error::None:Error::Busy;}
Error after(void *) {
    if(fault==2)return Error::Timeout;
    uint8_t marker[12]={8};put32(marker+8,u32(fence.command().data+16));
    return fence.complete({marker,sizeof(marker)})?Error::None:Error::Firmware;
}
bool txEvent(unsigned kind,uint64_t cookie) {
    BSSupplicantTxResult result={cookie};return channel.push(kind,reinterpret_cast<const uint8_t *>(&result),sizeof(result),0,1);
}
int publishLoss(BSSupplicantDisconnected &loss) {
    loss.previousGeneration=channel.generation();fault=0;
    security.port(0,keys);security.reset();keys.reset();integrity.reset();management.reset();fence.reset();data.reset();auth.reset();association.reset();eapol.reset();
#ifdef BIGSURF_PROCESS_TEST
    TestApStop();
#endif
    return channel.advance() && channel.push(BS_SUPPLICANT_EVENT_DISCONNECTED,reinterpret_cast<const uint8_t *>(&loss),sizeof(loss),5180);
}
}
extern "C" {
void TestKernelReset(void) {
    channel.unbind(&owner);auth.reset();association.reset();eapol.reset();security.reset();keys.reset();integrity.reset();management.reset();fence.reset();data.reset();
    txCount=keyCommands=lastTxKeyCommands=fault=0;lastLength=0;sequence=0;
    recovery.reset();faultInjected=false;
}
IOReturn BSDriverOpen(BSDriverConnection *c) {
    std::memset(c,0,sizeof(*c));c->connection=1;status(c);
    c->identity.version=1;c->identity.size=sizeof(c->identity);std::memcpy(c->identity.address,own,6);
    std::strcpy(c->identity.interfaceName,"en7");return kIOReturnSuccess;
}
void BSDriverClose(BSDriverConnection *c) {
#ifdef BIGSURF_PROCESS_TEST
    TestApStop();
#endif
    if(c->connection){channel.unbind(&owner);security.reset();keys.reset();integrity.reset();management.reset();}
    c->connection=0;
}
IOReturn BSDriverBind(BSDriverConnection *c) {if(!channel.bind(&owner))return kIOReturnExclusiveAccess;status(c);return 0;}
IOReturn BSDriverRefresh(BSDriverConnection *c) {status(c);return 0;}
// The upstream SME queries the radio's channel table before choosing a scan.
IOReturn BSDriverChannels(BSDriverConnection *,BSSupplicantChannels *out) {
    *out={};
    out->version=BS_SUPPLICANT_ABI_VERSION;
    out->size=sizeof(*out);
    out->sequence=1;
    for(const auto &ch:channels) {
        const unsigned flags=ch.passive?BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR:0;
        out->channels[out->count++]={SupplicantScan::frequency(ch.number),ch.number,flags};
    }
    for(const auto rate:rates) {
        out->rates2G[out->rateCount2G++]=(rate&127)*5;
        out->rates5G[out->rateCount5G++]=(rate&127)*5;
    }
    return kIOReturnSuccess;
}
// This radio advertises no roaming capability, as checked by BSDriverLink.
IOReturn BSDriverLink(BSDriverConnection *,BSSupplicantLink *) {return kIOReturnUnsupported;}
static IOReturn scanResult(const BSSupplicantScan &request) {
    if(!accepts(request.lease))return kIOReturnNotPermitted;
    if(!thermalReady())return kIOReturnBusy;
    wire::ScanRequest encoded;
    if(!SupplicantScan::build(request,channels,3,own,1,encoded))return kIOReturnBadArgument;
    bool selected=false,directed=false;
    for(unsigned i=0;i<encoded.count;++i)if(encoded.channels[i].number==36) {
        selected=true;
        for(unsigned j=0;j<request.ssidCount;++j)if((encoded.channels[i].flags&(1U<<j)) &&
            encoded.ssids[j].length==3 && !std::memcmp(encoded.ssids[j].data,"lab",3))directed=true;
    }
#ifdef BIGSURF_PROCESS_TEST
    if(selected)selected=TestApVisibleOnScan();
#endif
    if(!selected)return channel.push(BS_SUPPLICANT_EVENT_SCAN_DONE,nullptr,0)?0:kIOReturnNoSpace;
#if defined(BIGSURF_RECOVERY_TEST) && BIGSURF_RECOVERY_PHASE == 1
    if(!faultInjected){faultInjected=true;return TestKernelRecover(1)==1?kIOReturnSuccess:kIOReturnIOError;}
#endif
    // Beacon fixture, consumed by the actual backend BSS parser and upstream
    // scan selection. It offers only legacy rates and WPA2-PSK/CCMP.
    uint8_t beacon[128]={0x80};std::memset(beacon+4,0xff,6);
    std::memcpy(beacon+10,peer,6);std::memcpy(beacon+16,peer,6);
    put16(beacon+32,100);put16(beacon+34,0x431);
    size_t size=36;beacon[size++]=0;
#ifdef BIGSURF_HIDDEN_TEST
    beacon[size++]=directed?3:0;
    if(directed){beacon[0]=0x50;std::memcpy(beacon+size,"lab",3);size+=3;std::fprintf(stderr,"TEST_HIDDEN_PROBE\n");}
#else
    (void)directed;beacon[size++]=3;std::memcpy(beacon+size,"lab",3);size+=3;
#endif
    beacon[size++]=1;beacon[size++]=3;std::memcpy(beacon+size,rates,3);size+=3;
#ifdef BIGSURF_PROCESS_TEST
    const size_t rsn=TestApRsnInfo(beacon+size,sizeof(beacon)-size);if(!rsn)return kIOReturnIOError;size+=rsn;
#else
    const uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
    std::memcpy(beacon+size,rsn,sizeof(rsn));size+=sizeof(rsn);
#endif
    return channel.push(BS_SUPPLICANT_EVENT_SCAN_FRAME,beacon,size,5180) &&
        channel.push(BS_SUPPLICANT_EVENT_SCAN_DONE,nullptr,0)?0:kIOReturnNoSpace;
}

IOReturn BSDriverScan(BSDriverConnection *) {
    BSSupplicantScan request={};request.lease={1,sizeof(request.lease),channel.generation()};return scanResult(request);
}
IOReturn BSDriverMlProbe(BSDriverConnection *,const BSSupplicantMlProbe *) {return kIOReturnUnsupported;}
IOReturn BSDriverScanRequest(BSDriverConnection *,const BSSupplicantScan *request) {
    return request?scanResult(*request):kIOReturnBadArgument;
}

IOReturn BSDriverDisconnect(BSDriverConnection *) {return kIOReturnUnsupported;}
// The substituted kernel never advertises BS_SUPPLICANT_CAP_RADIO_POWER, so the
// backend never reaches these; they exist only to satisfy the radio-power ABI.
IOReturn BSDriverRadio(BSDriverConnection *,const BSSupplicantRadio *) {return kIOReturnUnsupported;}
IOReturn BSDriverRadioStatus(BSDriverConnection *,BSSupplicantRadioStatus *status) {
    if(status)std::memset(status,0,sizeof(*status));return kIOReturnUnsupported;
}
IOReturn BSDriverManagement(BSDriverConnection *,const BSSupplicantManagement *r) {
#ifdef BIGSURF_PMF_TEST
    if(!accepts(r->lease))return kIOReturnNotPermitted;
    if(!association.associated() || !security.managementProtected() ||
       management.begin(*r,own,peer,5180,sequence++,security.managementProtected(),keys.managementKey())!=Error::None)return kIOReturnNotReady;
    uint64_t cookie;if(!management.complete(1,cookie) || !txEvent(BS_SUPPLICANT_EVENT_MGMT_TX,cookie))return kIOReturnIOError;
    const auto frame=management.frame();TestApManagement(frame.data,frame.size);return 0;
#else
    (void)r;return kIOReturnUnsupported;
#endif
}
IOReturn BSDriverRoam(BSDriverConnection *,const BSSupplicantRoam *) {return kIOReturnUnsupported;}
IOReturn BSDriverDeauthenticate(BSDriverConnection *c,const BSSupplicantDeauthenticate *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
    SupplicantDisconnect disconnect;
    if(!disconnect.begin(*r,own,peer,sequence++,security.managementProtected() && keys.managementKey()) || !disconnect.complete(1))return kIOReturnBadArgument;
#ifdef BIGSURF_PROCESS_TEST
    TestApStop();
#endif
    security.reset();keys.reset();integrity.reset();management.reset();fence.reset();data.reset();auth.reset();association.reset();eapol.reset();
    if(!channel.advance() || !channel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0))return kIOReturnIOError;
    status(c);return 0;
}
// This fixture exercises the v1 transport exclusively.
IOReturn BSDriverMlAuth(struct BSDriverConnection *c,const struct BSSupplicantAuth *a,const struct BSMlPeer *p)
{(void)c;(void)a;(void)p;return kIOReturnUnsupported;}
IOReturn BSDriverMlAssociate(struct BSDriverConnection *c,const struct BSSupplicantAssociate *a,const struct BSMlSetup *s,uint16_t *refused)
{(void)refused;(void)c;(void)a;(void)s;return kIOReturnUnsupported;}
// The single-link radio does not expose a scoped-key selector.
IOReturn BSDriverMlRestore(struct BSDriverConnection *connection,const struct BSMlRestore *request)
{ (void)connection;(void)request;return kIOReturnUnsupported; }
IOReturn BSDriverMlKey(struct BSDriverConnection *c,const struct BSMlKey *key)
{ (void)c;(void)key;return kIOReturnUnsupported; }
IOReturn BSDriverMlInfo(struct BSDriverConnection *c,const struct BSMlQuery *q,struct BSMlAssociationInfo *i)
{(void)c;(void)q;(void)i;return kIOReturnUnsupported;}
IOReturn BSDriverAuthenticate(BSDriverConnection *,const BSSupplicantAuth *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
    if(!thermalReady())return kIOReturnBusy;
#if defined(BIGSURF_RECOVERY_TEST) && BIGSURF_RECOVERY_PHASE == 2
    if(!faultInjected){faultInjected=true;TestKernelRecover(1);return kIOReturnNotPermitted;}
#endif
    if(auth.stage(*r,own)!=Error::None)return kIOReturnBadArgument;
    auth.protectedSessionStarted();if(!auth.transmitFrame().data)return kIOReturnIOError;
    uint64_t cookie;if(!auth.complete(1,cookie) || !txEvent(BS_SUPPLICANT_EVENT_AUTH_TX,cookie))return kIOReturnIOError;
#ifdef BIGSURF_SAE_TEST
    return TestApAuthenticate(r->frame,r->length)?0:kIOReturnIOError;
#else
    uint8_t reply[30]={0xb0};std::memcpy(reply+4,own,6);std::memcpy(reply+10,peer,6);std::memcpy(reply+16,peer,6);put16(reply+26,2);
    return auth.accepts({reply,sizeof(reply)},5180,own) && channel.push(BS_SUPPLICANT_EVENT_AUTH_FRAME,reply,sizeof(reply),5180)?0:kIOReturnIOError;
#endif
}
#ifdef BIGSURF_SAE_TEST
int TestKernelAuthentication(const uint8_t *body,size_t length) {
    if(length<6 || length>4000)return 0;
    uint8_t reply[4096]={0xb0};std::memcpy(reply+4,own,6);std::memcpy(reply+10,peer,6);std::memcpy(reply+16,peer,6);
    std::memcpy(reply+24,body,length);
    return auth.accepts({reply,length+24},5180,own) && channel.push(BS_SUPPLICANT_EVENT_AUTH_FRAME,reply,length+24,5180);
}
int TestKernelSaePmk(uint8_t *pmk) {
    return TestApSaePmk(pmk,association.request().ies,association.request().ieLength);
}
#endif
IOReturn BSDriverAssociate(BSDriverConnection *,const BSSupplicantAssociate *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
    uint16_t seq;if(auth.reserveManagement(r->cookie,seq)!=Error::None)return kIOReturnNotReady;
    if(association.begin(*r,auth.request(),own,{rates,sizeof(rates)},0x431,seq)!=Error::None)return kIOReturnBadArgument;
    auto frame=association.frame();if(!channel.push(BS_SUPPLICANT_EVENT_ASSOC_REQUEST_IES,frame.data+28,frame.size-28,5180))return kIOReturnNoSpace;
    uint8_t reply[35]={0x10};std::memcpy(reply+4,own,6);std::memcpy(reply+10,peer,6);std::memcpy(reply+16,peer,6);
    put16(reply+24,0x431);put16(reply+28,0xc001);reply[30]=1;reply[31]=3;std::memcpy(reply+32,rates,3);
    if(association.response({reply,sizeof(reply)},5180,own,nullptr,commit)!=SupplicantAssociation::Response::Associated)return kIOReturnIOError;
    uint64_t cookie;if(!association.complete(1,cookie) || !txEvent(BS_SUPPLICANT_EVENT_ASSOC_TX,cookie))return kIOReturnIOError;
    if(!channel.push(BS_SUPPLICANT_EVENT_ASSOC_FRAME,reply,sizeof(reply),5180))return kIOReturnNoSpace;
#ifdef BIGSURF_PROCESS_TEST
    TestApAssociated();
#endif
    return 0;
}
IOReturn BSDriverEapol(BSDriverConnection *,const BSSupplicantEapol *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
#if defined(BIGSURF_RECOVERY_TEST) && BIGSURF_RECOVERY_PHASE == 4
    if(!faultInjected){faultInjected=true;TestKernelRecover(1);return kIOReturnNotPermitted;}
#endif
    if(fault==4) {
        if(!TestKernelPeerDisconnect(0))return kIOReturnIOError;
        std::fprintf(stderr,"TEST_AP_CANCELLED operation=eapol\n");return kIOReturnNotPermitted;
    }
    if(!association.associated() || eapol.begin(*r,own,peer,sequence++,keys.active(0,false))!=Error::None)return kIOReturnNotReady;
    ++txCount;lastTxKeyCommands=keyCommands;lastLength=r->length;lastEncrypted=!r->noEncrypt;std::memcpy(lastTx,r->data,r->length);
    uint64_t cookie;if(!eapol.complete(1,cookie) || !txEvent(BS_SUPPLICANT_EVENT_EAPOL_TX,cookie))return kIOReturnIOError;
#ifdef BIGSURF_PROCESS_TEST
    TestApTransmitted(r->data,r->length);
#endif
    return 0;
}
IOReturn BSDriverKey(BSDriverConnection *,const BSSupplicantKey *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
#if defined(BIGSURF_RECOVERY_TEST) && BIGSURF_RECOVERY_PHASE == 3
    if(!faultInjected && r->action){faultInjected=true;TestKernelRecover(1);return kIOReturnNotPermitted;}
#endif
    if(fault==3 && r->action) {
        if(!TestKernelPeerDisconnect(0))return kIOReturnIOError;
        std::fprintf(stderr,"TEST_AP_CANCELLED operation=key\n");return kIOReturnNotPermitted;
    }
    return security.key(*r,keys,nullptr,firmware,before,after)==Error::None?0:kIOReturnIOError;
}
IOReturn BSDriverPort(BSDriverConnection *,const BSSupplicantPort *r) {
    if(!accepts(r->lease))return kIOReturnNotPermitted;
    if(r->reserved || security.port(r->authorized,keys)!=Error::None)return kIOReturnNotReady;
#ifdef BIGSURF_PROCESS_TEST
    TestApPort(r->authorized);
#endif
    return 0;
}
IOReturn BSDriverReadEvent(BSDriverConnection *c,BSSupplicantEvent *event) {
    BSSupplicantRequest lease={1,sizeof(lease),c->status.generation};if(!accepts(lease))return kIOReturnNotPermitted;
#ifdef BIGSURF_PROCESS_TEST
    // Broker lifecycle test only: while this marker exists in the working
    // directory, each supplicant process receives one terminal ERROR, as the
    // kernel publishes once its recovery budget is spent. The backend then
    // closes the lease (unbinding here) and disables the interface upstream.
    static bool terminalPublished;
    if(!terminalPublished && !access("bigsurf-test-terminal-fault",F_OK)) {
        terminalPublished=true;
        if(!channel.push(BS_SUPPLICANT_EVENT_ERROR,nullptr,0,0,static_cast<unsigned>(Error::Firmware)))std::abort();
        std::fprintf(stderr,"TEST_TERMINAL_FAULT\n");
    }
#endif
    const auto *front=channel.front();if(!front)return kIOReturnNotReady;
    *event=*front;channel.pop();return 0;
}
int TestKernelPeerDisconnect(unsigned source) {
    if(source>2 || !auth.selected())return 0;
    BSSupplicantDisconnected loss={};
    if(source<2) {
        uint8_t frame[26]={};frame[0]=source?0xa0:0xc0;
        std::memcpy(frame+4,own,6);std::memcpy(frame+10,peer,6);std::memcpy(frame+16,peer,6);put16(frame+24,3);
        if(!peerDisconnect({frame,sizeof(frame)},5180,auth.request().frequency,own,peer,loss))return 0;
    } else {
        uint8_t missed[20]={};put32(missed+4,6);put32(missed+8,19);put32(missed+12,255);
        if(missedBeacons({missed,sizeof(missed)},0)!=BeaconLoss::Lost)return 0;
        loss.source=2;loss.reason=4;std::memcpy(loss.peer,peer,6);
    }
    return publishLoss(loss);
}
int TestKernelRecover(int dmaStopped) {
    BSSupplicantRecovery event={};
    Error failure=Error::Firmware;
#if defined(BIGSURF_RECOVERY_TEST) && BIGSURF_RECOVERY_PHASE >= 8
    const uint8_t packet[]={120,0,3,1};uint8_t copied[4];size_t size=0;
    CriticalTemperatureMailbox mailbox;CriticalTemperature report;
    if(!mailbox.observe(CriticalTemperatureNotification,{packet,sizeof(packet)}) ||
       !mailbox.take(copied,size) || !report.parse({copied,size},2))return 0;
    failure=Error::Thermal;thermalEntered=nowMilliseconds();thermalHoldoff.enter(thermalEntered);thermalReleasePending=true;
#endif
    const bool allowed=recovery.begin(failure,channel.generation(),nowMilliseconds(),event);
    security.port(0,keys);security.reset();management.reset();fence.reset();data.reset();auth.reset();association.reset();eapol.reset();
    if(dmaStopped){keys.reset();integrity.reset();}
#ifdef BIGSURF_PROCESS_TEST
    TestApStop();
#endif
    if(!channel.advance() || !channel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0))return 0;
    const bool recovered=allowed && publishRecoveryEpoch(channel,event,dmaStopped!=0);
    if(!recovered)channel.push(BS_SUPPLICANT_EVENT_ERROR,nullptr,0,0,static_cast<unsigned>(Error::Firmware));
    std::fprintf(stderr,recovered?"TEST_FW_RECOVERY attempt=%u\n":"TEST_FW_FATAL attempt=%u\n",event.attempt);
    if(TestKernelAuthorized() || TestKernelData())return 0;
    if(failure==Error::Thermal) {
        BSSupplicantScan earlyScan={};earlyScan.lease={1,sizeof(earlyScan.lease),channel.generation()};
        BSSupplicantAuth earlyAuth={};earlyAuth.lease=earlyScan.lease;
        if(scanResult(earlyScan)!=kIOReturnBusy || BSDriverAuthenticate(nullptr,&earlyAuth)!=kIOReturnBusy)return 0;
        std::fprintf(stderr,"TEST_THERMAL_BLOCKED\n");
    }
    return recovered?1:2;
}
#ifdef BIGSURF_PMF_TEST
int TestKernelManagement(const uint8_t *frame,size_t size,uint32_t status) {
    if(!association.associated() || fence.pending())return 0;
    uint8_t out[4096];size_t length=0;bool verified=false;
    const auto result=SupplicantManagement::receive({frame,size},status,security.managementProtected(),own,peer,
        keys,integrity,out,sizeof(out),length,verified);
    if(result==SupplicantManagement::Rx::Unprotected)
        return channel.push(BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT,out,length,5180)?1:0;
    if(result!=SupplicantManagement::Rx::Accepted)return 0;
    BSSupplicantDisconnected loss={};
    if(peerDisconnect({out,length},5180,5180,own,peer,loss))return publishLoss(loss)?2:0;
    return out[0]==0xd0 && verified && channel.push(BS_SUPPLICANT_EVENT_MGMT_RX,out,length,5180,1)?3:0;
}
#endif
int TestKernelReceive(const uint8_t *payload,size_t length,uint64_t pn) {
    if(length>BS_SUPPLICANT_MAX_EAPOL)return 0;
    uint8_t frame[4096]={8},out[4096]={};frame[1]=pn?0x42:2;
    std::memcpy(frame+4,own,6);std::memcpy(frame+10,peer,6);std::memcpy(frame+16,peer,6);
    unsigned offset=24;
    if(pn){frame[24]=pn;frame[25]=pn>>8;frame[27]=0x20;for(unsigned i=0;i<4;++i)frame[28+i]=pn>>(16+8*i);offset+=8;}
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0,0x88,0x8e};std::memcpy(frame+offset,snap,8);std::memcpy(frame+offset+8,payload,length);
    bool encrypted=false;const auto size=SupplicantEapol::receive({frame,offset+8+length},pn?0x243:3,own,peer,keys,out,sizeof(out),encrypted);
    return size && channel.push(BS_SUPPLICANT_EVENT_EAPOL_RX,out,size,5180,encrypted?1:0);
}
size_t TestKernelLastTx(uint8_t *out,size_t capacity,int *encrypted) {
    if(capacity<lastLength)return 0;std::memcpy(out,lastTx,lastLength);*encrypted=lastEncrypted;return lastLength;
}
unsigned TestKernelTxCount(void){return txCount;}
unsigned TestKernelKeyCommands(void){return keyCommands;}
unsigned TestKernelLastTxKeyCommands(void){return lastTxKeyCommands;}
int TestKernelAuthorized(void){return security.authorized(keys);}
int TestKernelMatches(unsigned id,int group,const uint8_t *material){return id>=4?integrity.matches(id,material,16):keys.matches(id,group!=0,material,16);}
int TestKernelData(void) {
    uint8_t ethernet[64]={},frame[128]={};std::memcpy(ethernet,peer,6);std::memcpy(ethernet+6,own,6);ethernet[12]=8;
    return SupplicantData::transmit({ethernet,sizeof(ethernet)},own,peer,sequence++,security,keys,frame,sizeof(frame))==82 && frame[1]==0x41;
}
void TestKernelFault(unsigned value){fault=value;}
int TestKernelGroupFrame(unsigned id,uint64_t pn) {
    uint8_t frame[64]={8,0x42},ethernet[64]={};
    frame[4]=1;std::memcpy(frame+10,peer,6);std::memcpy(frame+16,peer,6);
    frame[24]=pn;frame[25]=pn>>8;frame[27]=(id<<6)|0x20;
    for(unsigned i=0;i<4;++i)frame[28+i]=pn>>(16+8*i);
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0,8,0};std::memcpy(frame+32,snap,8);
    return data.receive({frame,sizeof(frame)},0x243,own,peer,security,keys,ethernet,sizeof(ethernet))!=0;
}
}
