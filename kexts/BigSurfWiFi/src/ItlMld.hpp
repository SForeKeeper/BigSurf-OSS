// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "MldTransport.hpp"
#include "MldTxQueue.hpp"
#include "Wire.hpp"
#include "SupplicantChannel.hpp"
#include "MldResources.hpp"
#include "MlAssociation.hpp"
#include "Emlsr.hpp"
#include "MlRsnKeys.hpp"
#include "SupplicantAuth.hpp"
#include "SupplicantAssociation.hpp"
#include "SupplicantEapol.hpp"
#include "SupplicantData.hpp"
#include "SupplicantDisconnect.hpp"
#include "SupplicantManagement.hpp"
#include "SupplicantRecovery.hpp"
#include "SupplicantScan.hpp"
#include "SixGhz.hpp"
#include "SupplicantRadio.hpp"
#include "SupplicantRoam.hpp"
#include "MultipleBssid.hpp"
#include "MultiLinkScan.hpp"

#include "PlatformFirmware.hpp"
#include "MccPolicy.hpp"
#include "Negotiation.hpp"
#include "BlockAck.hpp"
#include "RxFrame.hpp"
#include "TxCommand.hpp"
#include <compat.h>
#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_proto.h>
#include <net80211/ieee80211_crypto.h>
#include <IOKit/network/IOEthernetController.h>

namespace bigsurf { template<class Mld,class NowFn> Error executeItlMldTopReset(Mld &,NowFn); }

class ItlMld : public OSObject, public MldSink {
    OSDeclareDefaultStructors(ItlMld)
    template<class Mld,class NowFn> friend bigsurf::Error bigsurf::executeItlMldTopReset(Mld &,NowFn);
    IOEthernetController *controller=nullptr;IOWorkLoop *loop=nullptr;
    IOTimerEventSource *stateTimer=nullptr,*txTimer=nullptr,*watchdogTimer=nullptr,*roamTimer=nullptr;
    // #92 roaming: connected-scan candidates, the BSS a roam teardown left
    // (Current AP of the reassociation) and the bounded link hold.
    bigsurf::RoamCandidates roamCandidates{IOMalloc,IOFree};
    uint8_t roamPrevious[6]={};bool roamPreviousValid=false,roamTeardown=false,roamHold=false,roamAdded=false;
    bigsurf::MultipleBssid multipleBssid;
    bigsurf::MultiLinkScan multiLinkScan;

    uint32_t roamHoldExpiries=0,roamReplays=0;
    // RoamInPlace: roams torn down with the firmware running; RoamRestarts:
    // roams that fell back to the firmware restart (disable()).
    uint32_t roamInPlaceCount=0,roamRestartCount=0;
    MldTransport *transport=nullptr;MldTxQueue management,data;
    bigsurf::SupplicantChannel supplicantChannel;uint32_t supplicantScanDrops=0,scanAborts=0,mccDuplicateChubs=0,unboundScansIdle=0;
    bigsurf::MldResources resources;
    bigsurf::MlAssociation ml;
    bigsurf::MlRsnKeys mlKeys;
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
    bigsurf::Error buildMlProfile(unsigned,const BSMlCandidate &,bigsurf::Bytes,bool,const BSSupplicantAssociate &);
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
    void serviceEmlsr();
    unsigned completedLink(unsigned station) const {
        const auto *owner=resources.byStation(station);
        return ml.selected && owner && owner->stationAdded?owner->specId+1U:0;
    }
    bigsurf::MldLink *rxOwner(uint32_t status,const uint8_t *transmitter);
    bigsurf::MldLink legacyLink;
    bigsurf::CcmpKeys keys{resources.pairwise,legacyLink.groupKeys};
    void publishOwnership(bool authorized);
    bigsurf::SupplicantAuth externalAuth;
    bigsurf::SupplicantAssociation externalAssociation;
    bigsurf::SupplicantEapol externalEapol;
    uint8_t eapolReceive[BS_SUPPLICANT_MAX_EAPOL+8]={};
    bigsurf::SupplicantSecurity externalSecurity;
    bigsurf::SupplicantData externalData;
    bigsurf::SupplicantDisconnect externalDisconnect;
    bigsurf::SupplicantManagement externalManagement;
    uint8_t managementReceive[4096]={};
    BSSupplicantDisconnected pendingLoss={};uint32_t lossFrequency=0;
    bool lossPending=false;unsigned supplicantOperations=0;
    bigsurf::RecoveryBudget recoveryBudget;
    bigsurf::ThermalHoldoff thermalHoldoff;
    bigsurf::BiosPower biosPower;
    bigsurf::BiosSar biosSar;
    bigsurf::BiosPpag biosPpag;
    bool antennaVendorApproved=false;
    bigsurf::MccDeferred mccWork;
    bigsurf::MccRestartIntent mccRestart;
    uint32_t mccPolicySequence=0,scanSubmissions=0;
    bigsurf::RadioPower radioPower;
    // Firmware power-save state published as "FirmwarePowerSave" on controller;
    // all fields are read and written on the controller command gate (#908).
    bool powerConfigured=false;uint16_t devicePowerFlags=0;
    bigsurf::wire::MacPower activeMacPower={};const char *publishedPowerSave=nullptr;
    void publishPowerSave();
    // All link negotiations share the current MCC width permissions.
    bigsurf::ht::Regulatory regulatoryWidths;
    // RX block-ack agreements and the reorder pool (about 1 MiB): one full
    // HE window of 256 MPDUs (#670) fits while a hole is outstanding.
    bigsurf::ba::Agreements<256> blockAck;
    uint32_t blockAckReclaimAnomalies=0,undeaggregatedAmsdus=0,txResponsesIgnored=0;
    bigsurf::RxCounters rxStats; // cumulative per driver instance
    uint32_t txRingBlocked=0,txOutputDropped[2]={},txQueueStalls=0,txOutputHeld=0,txOutputHoldReason=0;bigsurf::TxProgressWatchdog txProgress;
    void receiveData(uint8_t *frame,size_t size,uint32_t status,uint32_t reorder,uint8_t amsduInfo,uint8_t macFlags2,uint32_t rate);
    void deliverData(bigsurf::Bytes frame,uint32_t status,bool samePn);
    void blockAckAction(bigsurf::Bytes frame);
    void blockAckRelease(uint8_t baid,uint16_t nssn);
    bigsurf::Error transmitBlockAck(const uint8_t *frame,size_t size,bool protect);
    bigsurf::Error addBaid(uint8_t tid,uint16_t ssn,uint16_t window,uint8_t &baid);
    bigsurf::Error removeBaid(uint8_t tid);
    void releaseReorder();
    void serviceLink();
    void publishNegotiation();
    // #671 our capabilities: NVM SKU and antennas, VHT 160 from the NVM
    // channels, the EHT reduced-SKU and step_urm inputs from the transport.
    bigsurf::ht::Own ownCapabilities() const;
    void publishEventDrops();uint32_t publishedEventDrops[19]={};
    bigsurf::Error queryMcc(uint16_t,uint8_t,bool refresh=false);
    void queueMcc(bigsurf::Bytes);
    void serviceMcc();
    void regulatoryDisconnect();
    bool policyBlocked() const {return mccWork.blocked() || lossPending;}
    BSSupplicantRecovery pendingRecovery={};
    bigsurf::Error pendingFault=bigsurf::Error::None;
    uint64_t faultGeneration=0,recoveryRequests=0;
    bool faultTransition=false,faultRecoverable=false,restartAfterFault=false,startRecoverable=false;
    void connectionLost(BSSupplicantDisconnected,uint32_t);
    void finishConnectionLoss();
    void finishSupplicantOperation();
    // A notification can arrive inside an EAPOL/key TX-drain callback. Close
    // traffic immediately, but let that helper unwind before resetting it.
    struct SupplicantOperation {
        ItlMld *self;
        explicit SupplicantOperation(ItlMld *s):self(s){++self->supplicantOperations;}
        ~SupplicantOperation(){if(!--self->supplicantOperations)self->finishSupplicantOperation();}
    };
    bigsurf::RxKeyFence keyFence;
    uint8_t ethernetScratch[4096]={};
    ieee80211com radio={};bigsurf::wire::Nvm nvm;
    int (*stackNewState)(ieee80211com *,ieee80211_state,int)=nullptr;
    ieee80211_state requested=IEEE80211_S_INIT;int requestedArgument=0;
    bool attached=false,enabled=false,scanning=false,stateAdded=false,txAdded=false;
    bool sleeping=false,resumeEnable=false;
    uint32_t scanUid=0;uint8_t response[4096]={};
    bool watchdogAdded=false,sessionRequested=false,authenticationPending=false,watchdogIdleCadence=false;
    unsigned sessionTicks=0,scanTicks=0,watchdogTicks=0,externalAuthTicks=0;
    // Sub-second state machines (100 ms ticks: scan, session-start, auth/assoc TX report budgets,
    // in-flight data or management TX descriptors, legacy mgt_timer, policy blocks, and buffered
    // Block-Ack reorder holes) run at kWatchdogFastMS; an enabled radio with none active arms
    // kWatchdogIdleMS (5 s, half of BZ IWL_LONG_WD_TIMEOUT = 10 s in iwlwifi/cfg/bz.c:27; Linux
    // tx-gen2.c:1421 arms txq->stuck_timer only while a queue is non-empty) (#1041).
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
    // Linux mld/session-protect.c: a window of IWL_MLD_SESSION_PROTECTION_ASSOC_TIME_MS
    // (900 TU sent) is re-scheduled before a management frame unless more than
    // IWL_MLD_SESSION_PROTECTION_MIN_TIME_MS (400 ms) remain.
    static constexpr uint64_t SessionProtectionNs=878ULL*1024ULL*1000ULL,SessionMinimumNs=400ULL*1000000ULL;
    uint64_t sessionEndNs=0;
    uint32_t malformedAssociationResponses=0;
    static uint64_t uptimeNs() {uint64_t a=0,n=0;clock_get_uptime(&a);absolutetime_to_nanoseconds(a,&n);return n;}
    bool sessionAmple() const {return sessionRequested && sessionEndNs && sessionEndNs>uptimeNs()+SessionMinimumNs;}
    uint8_t txScratch[4096]={},mlRxFrame[4096]={};bigsurf::wire::ScanRequest scanScratch={};
    BSSupplicantScan externalScan={};
    BSMlProbeTarget externalProbe={};
    bool mlResponseSeen=false;
    uint16_t mlResponseLinks=0;

    // #672 the 6 GHz band (NVM, then each applied MCC map) and the split scan.
    bigsurf::six::Band sixBand;bigsurf::six::Scan sixScan;
    // #673 the 6 GHz channels nodes point at (outside ic_channels[], whose
    // IEEE numbers 6 GHz reuses), the 6 GHz
    // permissions for chandef selection and the connections refused there.
    ieee80211_channel sixChannels[bigsurf::six::Count]={};
    bigsurf::ht::Permission sixPermissions[234]={};uint32_t sixRefusals=0;
    // The chandef for a scanned node (mac80211 ieee80211_determine_chan_mode),
    // with the regulatory permissions of its band.
    void selectCapabilities(bigsurf::ht::Link &,bigsurf::Bytes,unsigned,bigsurf::ht::Band);
    void negotiate(ieee80211_node *node,unsigned control,bigsurf::ht::Band band);
    bool scanQueued=false;
    bigsurf::Error command(bigsurf::CommandId,const void *,size_t,uint8_t fallback=99,unsigned timeoutMs=1000);
    bool attachFirmware();
    bigsurf::Error initializePhy();bigsurf::Error configureRuntime();bigsurf::Error loadNvm();
    bigsurf::Error mac(unsigned action,bool associated);bigsurf::Error link(bigsurf::MldLink &,const ieee80211_node *,bigsurf::wire::LinkPhase);
    bigsurf::Error authenticate();bigsurf::Error associate();bigsurf::Error scan(bool sixGhzPart=false);void abortScan();
    // Connected scans (#530). The link load picks their timing; connectedScans
    // times them. scanAborts (ScanAbortCount) counts completions the firmware
    // reported as aborted, scanDisconnectAborts the local disconnects whose
    // scan completion arrived within the abort wait, scanUnreported
    // the scans that ended with no completion (abort wait expired, or the
    // firmware stopped under the scan). scanFrameDrops sums the scan frames
    // refused by the event ring over all scans. All written on the command gate.
    bigsurf::ScanCadence connectedScans;
    uint32_t scanTypeCounts[4]={},scanDisconnectAborts=0,scanUnreported=0,scanFrameDrops=0;
    void requestStatistics(bool enable);void scanStopped();void publishConnectedScans();
    void reportScanFrame(bigsurf::Bytes,unsigned);
    bigsurf::Error restartRuntime();bigsurf::Error roamInPlace();void clearSupplicantState();
    bigsurf::Error activateRuntime(bool recoverable=false);
    bigsurf::Error protectSession(bool awaitStart=true);bigsurf::Error cancelSession();
    bigsurf::Error configureStation(bigsurf::MldLink &,const ieee80211_node *,bool associated);
    bigsurf::Error configureRates(const bigsurf::MldLink &,const ieee80211_node *);
    bigsurf::Error transmitSupplicantAuth();
    bigsurf::Error drainSupplicantData();
    static bigsurf::Error beforeSupplicantKey(void *);
    static bigsurf::Error afterSupplicantKey(void *);
    void drainSupplicantOutput();
    static bigsurf::Error commitSupplicantAssociation(void *,const bigsurf::SupplicantAssociation::Negotiated &);
    void receive(bigsurf::Bytes);void drainTx();void fail(bigsurf::Error);
    static int newState(ieee80211com *,ieee80211_state,int);
    static void startOutput(_ifnet *);
    static void stateAction(OSObject *,IOTimerEventSource *);
    static void txAction(OSObject *,IOTimerEventSource *);
    static void watchdogAction(OSObject *,IOTimerEventSource *);
    static void roamAction(OSObject *,IOTimerEventSource *);
    void publishLink(bool active);
    const bigsurf::RoamCandidates::Entry *selectedBss(const uint8_t *,unsigned,const uint8_t *,unsigned,bigsurf::RoamCandidates::Use use=bigsurf::RoamCandidates::Use::Single) const;
    static bigsurf::Error sendKey(void *,const bigsurf::wire::SecurityKey &);
    static int setKey(ieee80211com *,ieee80211_node *,ieee80211_key *);
    static void deleteKey(ieee80211com *,ieee80211_node *,ieee80211_key *);
public:
    // BigSurfWiFi::outputAction outcomes. mac80211 never fails a transmit
    // with an error: frames are held while the port is briefly not usable
    // (key change, policy query) and dropped and counted otherwise.
    // True when the packet goes onto the send queue (queued or held).
    bool acceptOutput(unsigned queued) {
        const bool linked=enabled && legacyLink.queuesReady && radio.ic_bss && !lossPending &&
            supplicantChannel.bound() && externalAssociation.associated();
        switch(bigsurf::decideOutput(queued,authorized(),linked)) {
        case bigsurf::OutputDecision::Queue:return true;
        case bigsurf::OutputDecision::Hold:++txOutputHeld;txOutputHoldReason=unauthorizedReason();return true;
        case bigsurf::OutputDecision::DropFull:++txOutputDropped[0];return false;
        case bigsurf::OutputDecision::DropNoLink:++txOutputDropped[1];return false;
        }
        return false;
    }
    // Which authorized() condition is false, as bits (registry diagnostic):
    // 1 policy, 2 keys faulted, 4 disabled, 8 no station, 16 not RUN, 32 no
    // BSS, 64 key fence, 128 security owner (port/keys/changing).
    unsigned unauthorizedReason() const {
        unsigned bits=0;
        if(policyBlocked())bits|=1;
        if(keys.faulted())bits|=2;
        if(!enabled)bits|=4;
        if(!legacyLink.queuesReady)bits|=8;
        if(radio.ic_state!=IEEE80211_S_RUN)bits|=16;
        if(!radio.ic_bss)bits|=32;
        if(supplicantChannel.bound() && keyFence.pending())bits|=64;
        if(supplicantChannel.bound() && !externalSecurity.authorized(keys))bits|=128;
        return bits;
    }
    bool stackScanTransition=false;
    bigsurf::SupplicantChannel &supplicant() {return supplicantChannel;}
    bool bindSupplicant(const void *);void unbindSupplicant(const void *);
    bigsurf::Error scanSupplicant(const BSSupplicantScan *request=nullptr,const BSMlProbeTarget *probe=nullptr);
    bigsurf::Error roamSupplicant(const BSSupplicantRoam &);
    bigsurf::Error authenticateSupplicant(const BSSupplicantAuth &,const BSMlPeer *ap=nullptr);
    // The owner queries under the same command gate that commits the AP response.
    bool mlInfo(const BSMlQuery &query,BSMlAssociationInfo &out) const {
        if(!externalAssociation.associated() || !ml.selected || !ml.info.accepted ||
           ml.info.query.lease.generation!=query.lease.generation || ml.info.query.cookie!=query.cookie)return false;
        out=ml.info;return true;
    }
    bigsurf::Error associateSupplicant(const BSSupplicantAssociate &,const BSMlSetup *setup=nullptr,uint16_t *refused=nullptr);
    bigsurf::Error eapolSupplicant(const BSSupplicantEapol &);
    bigsurf::Error keySupplicant(const BSSupplicantKey &);
    bigsurf::Error transmitRobust(bigsurf::Bytes,bool);
    bigsurf::Error restoreMlLink(const BSMlRestore &);
    bigsurf::Error mlKeySupplicant(const BSMlKey &);
    bigsurf::Error finishKey(const BSSupplicantKey &,bigsurf::Error);
    bigsurf::Error portSupplicant(const BSSupplicantPort &);
    bigsurf::Error deauthenticateSupplicant(const BSSupplicantDeauthenticate &);
    bigsurf::Error managementSupplicant(const BSSupplicantManagement &);
    bigsurf::Error radioSupplicant(const BSSupplicantRadio &);
    void radioStatus(BSSupplicantRadioStatus &) const;
    void linkStatus(BSSupplicantLink &) const;
    void channelStatus(BSSupplicantChannels &) const;
    // Runs on the controller IOCommandGate from BigSurfWiFi::topResetAction;
    // may sleep across stop, Bluetooth Prepare/Complete, TOP-reset polling, and
    // firmware start. Never arrives before attach() finishes or after detach().
    bigsurf::Error requestTopReset();
    bool attach(IOEthernetController *,IOPCIDevice *,IOWorkLoop *,OSDictionary *);
    void detach();
    bigsurf::Error enable();bool disable(bool notify=true);
    // #947 system sleep and the hibernation image, as mac80211's quiesce and
    // drv_stop: powerDown stops the six timers, the firmware and DMA without
    // an event; powerUp publishes one recovery epoch so the bound supplicant
    // restarts the firmware through its existing recovery scan.
    bool powerDown();void powerUp();bool asleep() const {return sleeping;}
    ieee80211com *com() {return &radio;}
    // #673 a node's IEEE channel number and band: 6 GHz nodes point into
    // sixChannels, every other node into ic_channels[]. False without a channel.
    bool nodeChannel(const ieee80211_node *node,unsigned &number,bigsurf::ht::Band &band);
    void notification(bigsurf::CommandId,bigsurf::Bytes) override;
    void transportFailed(bigsurf::Error error) override {fail(error);}
    bool authorized() const {
        if(esr.changing || esr.lost || policyBlocked() || keys.faulted() || !enabled || !legacyLink.queuesReady || radio.ic_state!=IEEE80211_S_RUN || !radio.ic_bss)return false;
        if(supplicantChannel.bound())return !keyFence.pending() && externalSecurity.authorized(keys);
        return !(radio.ic_flags&IEEE80211_F_RSNON) || (radio.ic_bss->ni_port_valid && keys.active(radio.ic_bss->ni_pairwise_key.k_id,false));
    }
};
