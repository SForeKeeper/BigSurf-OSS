// SPDX-License-Identifier: BSD-3-Clause
// Command-gate link selection and c107 station migration for an authorized
// MLD. The watchdog starts transactions; inline RX callbacks only post work.
MldLink *ItlMld::rxOwner(uint32_t status,const uint8_t *transmitter) {
    if(!ml.selected)return &legacyLink;
    auto *owner=(status&4)?resources.byStation((status>>24)&31):
        (!memcmp(transmitter,legacyLink.peer,6)?&legacyLink:
         partner.added && !memcmp(transmitter,partner.peer,6)?&partner:nullptr);
    return owner && owner->stationAdded && (resources.active&owner->specBit())?owner:nullptr;
}

// iwl_mld_update_sta_resources changes TXQs, the PTK and then BAIDs.
// Each successful command advances its own ownership before the next send.
Error ItlMld::emlsrMasks(bool expand,const MldLink &keep) {
    const uint32_t one=keep.stationBit(),both=legacyLink.stationBit()|partner.stationBit();
    const uint32_t old=expand?one:both,next=expand?both:one;
    for(unsigned q=0;q<2;++q) {
        if(bool(esr.queues&(1U<<q))==expand)continue;
        wire::QueueConfiguration cmd={};
        cmd.operation=2;cmd.stationMask=old;cmd.tid=q?0:15;
        put32(reinterpret_cast<uint8_t *>(&cmd)+12,next);
        const auto result=command(QueueConfiguration,&cmd,sizeof(cmd));
        if(result!=Error::None)return result;
        (q?data:management).stationsChanged(next);
        esr.queues^=1U<<q;
    }
    if(mlKeys.owners.ptkStationMask!=next) {
        // SEC_KEY MODIFY carries no key bytes or PN. Firmware retains the
        // transmitter sequence and the host retains every per-TID replay slot.
        uint32_t cmd[sizeof(wire::SecurityKey)/4]={2,old,next,0,0x22};
        const auto result=command(SecurityKey,cmd,sizeof(cmd));
        if(result!=Error::None){keys.invalidate();return result;}
        mlKeys.owners.ptkStationMask=resources.pairwise.stationMask=next;
    }
    const unsigned live=blockAck.reorder.tids();
    for(unsigned tid=0;tid<8;++tid) {
        if(!(live&(1U<<tid)) || bool(esr.baids&(1U<<tid))==expand)continue;
        const uint32_t cmd[]={1,old,next,tid};
        const auto result=command(ba::BaidConfiguration,cmd,sizeof(cmd));
        if(result!=Error::None)return result;
        esr.baids^=1U<<tid;esr.baStations[tid]=next;
    }
    return Error::None;
}

// iwl_mld_deactivate_link cancels session protection before disabling ACTIVE.
// Firmware can deliver a final missed-beacon report inside either command.
Error ItlMld::deactivateAffiliate(MldLink &drop,const ieee80211_node *node) {
    esr.retiringFw=drop.fwId;
    if(&drop==&legacyLink && sessionRequested) {
        const auto result=cancelSession();
        if(result!=Error::None)return result;
    }
    if(resources.active&drop.specBit())return link(drop,node,wire::LinkPhase::Deactivate);
    return Error::None;
}

Error ItlMld::removeAffiliate(bool keepPartner) {
    auto &drop=keepPartner?legacyLink:partner;
    auto &keep=keepPartner?partner:legacyLink;
    auto *node=keepPartner?radio.ic_bss:&partnerNode;
    const unsigned droppedId=drop.specId;
    auto result=deactivateAffiliate(drop,node);
    if(result==Error::None && drop.stationAdded) {
        result=mlKeys.switchGroupKeys(drop.specId,resources.pairwise,drop.groupKeys,
                                      drop.integrityKeys,false,this,sendKey);
        if(result==Error::None)result=emlsrMasks(false,keep);
        if(result==Error::None) {
            const wire::StationRemove cmd={drop.stationId};
            result=command(StationRemove,&cmd,sizeof(cmd));
            if(result==Error::None)resources.stationRemoved(drop);
        }
    }
    if(result==Error::None && drop.added)result=link(drop,node,wire::LinkPhase::Remove);
    if(result==Error::None && drop.phyBound) {
        const auto &c=drop.negotiation.chandef;
        auto phy=wire::phyContext(3,c.control,ht::phyBand(c.band),c.phyWidth(),c.controlPosition(),c.punctured);
        phy.id=drop.phyId;
        result=command(PhyContext,&phy,sizeof(phy));
    }
    if(result==Error::None){
        resources.primaryLink=keep.specId;
        resources.release(drop);esr.baids=0;
        if(keepPartner){
            // Keep net80211's allocated node and its sequence space. Only
            // the BSS fields used by firmware move to the surviving link.
            auto *bss=radio.ic_bss;
            ml.binding[droppedId].save(bss->ni_intval,bss->ni_dtimperiod,{bss->ni_rates.rs_rates,bss->ni_rates.rs_nrates},
                                       legacyLink.profileIndex,legacyLink.profileTransmitter);
            ml.partners[droppedId]=legacyLink.negotiation;
            resources.adopt(legacyLink,partner);
            bss->ni_chan=partnerNode.ni_chan;bss->ni_rates=partnerNode.ni_rates;
            bss->ni_capinfo=partnerNode.ni_capinfo;bss->ni_intval=partnerNode.ni_intval;
            bss->ni_dtimperiod=partnerNode.ni_dtimperiod;memcpy(bss->ni_bssid,legacyLink.peer,6);
            esr.externalLoad=esr.ownLoad=0;esr.primaryQbss=-1;
        }
    }
    esr.retiringFw=MldLink::Invalid;
    return result;
}

// The caller has reserved IDs and materialized the negotiated affiliate.
// Keep submissions quiescent across command waits. A known refusal before
// ACTIVE unwinds just the addition. A lost ACK or failed rollback requires
// firmware recovery because the host cannot establish the installed mask.
Error ItlMld::changeEmlsr(bool enter,bool handoff) {
    SupplicantOperation operation(this);
    if(esr.changing || partner.specId==MldLink::Invalid)return Error::NotReady;
    esr.changing=true;
    const auto epoch=supplicantChannel.generation();
    auto result=drainBoundary([&](){return management.pending() || data.pending();},
        [&](){return transport->dispatchPending();},
        [&](){return enabled && !policyBlocked() && epoch==supplicantChannel.generation();},[](){IOSleep(1);});
    // Drain host reorder holes before an ID can disappear. The BA session
    // and sequence head continue. Firmware's RXQ marker separates frames
    // decoded with the old station-set keys from the new mapping.
    if(result==Error::None && (!enter || handoff))releaseReorder();
    if(result==Error::None && (!keyFence.begin() || !transport->suppressRxData(true) ||
                                !transport->dispatchPending()))result=Error::NotReady;
    if(result==Error::None && (!enabled || policyBlocked() || epoch!=supplicantChannel.generation()))result=Error::NotReady;
    if(result==Error::None && enter) {
        const auto &c=partner.negotiation.chandef;
        auto phy=wire::phyContext(1,c.control,ht::phyBand(c.band),c.phyWidth(),c.controlPosition(),c.punctured);
        phy.id=partner.phyId;
        result=link(partner,&partnerNode,wire::LinkPhase::Add);
        if(result==Error::None) {
            result=command(PhyContext,&phy,sizeof(phy));
            partner.phyBound=result==Error::None;
        }
        if(result==Error::None)result=link(partner,&partnerNode,wire::LinkPhase::Bind);
        if(result==Error::None)result=configureStation(partner,&partnerNode,true);
        if(result==Error::None)result=configureRates(partner,&partnerNode);
        if(result==Error::None)result=emlsrMasks(true,legacyLink);
        if(result==Error::None)result=mlKeys.switchGroupKeys(partner.specId,resources.pairwise,partner.groupKeys,
                                                             partner.integrityKeys,true,this,sendKey);
        // When selection chooses a new single best link, mac80211 uses
        // the union for station resources without enabling EML on the pair.
        if(result==Error::None && handoff)result=deactivateAffiliate(legacyLink,radio.ic_bss);
        if(result==Error::None)result=link(partner,&partnerNode,wire::LinkPhase::Activate);
        if(result==Error::None && c.band==ht::Band::Ghz6) {
            wire::TxPowerConstraints constraint={};
            if(six::txPowerConstraints(partner.negotiation,sixBand,constraint)) {
                constraint.link=partner.fwId;
                result=command(ApTxPowerConstraints,&constraint,sizeof(constraint),1);
            }
        }
        if(result==Error::None)result=link(partner,&partnerNode,wire::LinkPhase::Associated);
    } else if(result==Error::None) {
        // BA sessions may have started or stopped after entry.
        esr.baids=blockAck.reorder.tids();
        result=removeAffiliate(esr.survivor==partner.specId ||
            (esr.survivor==MldLink::Invalid && resources.primaryLink==partner.specId));
    }
    if(result==Error::None && handoff){
        result=removeAffiliate(true);
        if(result!=Error::None)fail(result);
    }
    if(result==Error::None && powerConfigured) {
        result=command(MacPowerTable,&activeMacPower,sizeof(activeMacPower));
        if(result!=Error::None)keys.invalidate();
    }
    if(result!=Error::None) {
        esr.lastError=static_cast<unsigned>(result);
        if(!enter || keys.faulted() || result==Error::Timeout || result==Error::DeviceGone ||
           policyBlocked() || removeAffiliate(false)!=Error::None)fail(result);
        else if(handoff && !(resources.active&legacyLink.specBit()) &&
                link(legacyLink,radio.ic_bss,wire::LinkPhase::Activate)!=Error::None)fail(result);
    }
    // The RXQ marker can release a survivor payload inside the final command
    // wait. Arm the delivery timestamp before sending that marker.
    if(!enter && result==Error::None && esr.missed && legacyLink.specId==esr.beaconExit.kept) {
        auto &loss=esr.beaconExit;
        loss.beaconMs=esr.lastBeacon[loss.dropped];loss.payloadMs=esr.lastPayload[loss.dropped];
        loss.removedMs=monotonicMilliseconds();
    }
    if(keyFence.pending() && !policyBlocked()){
        const auto fence=afterSupplicantKey(this);
        if(fence!=Error::None){keys.invalidate();fail(fence);result=fence;}
    }
    if(!enter && esr.missed) {
        esr.missed=false;
        esr.survivor=MldLink::Invalid;
    }
    esr.retiringFw=MldLink::Invalid;
    esr.changing=false;
    publishOwnership(authorized());
    if(authorized())txTimer->setTimeoutMS(0);
    return result;
}

// RX may report a transition while a firmware command is waiting. Defer
// context teardown to the watchdog after the gate's outer transaction.
void ItlMld::emlsrNotification(CommandId id,Bytes bytes,unsigned version) {
    if(id.group==5 && bytes.size==8 && version==2) {
        const auto action=bigsurf::u32(bytes.data);
        controller->setProperty("EmlsrRecommendation",action,32);
        controller->setProperty("EmlsrLeaveReason",bigsurf::u32(bytes.data+4),32);
        if(action==0 && partner.added)esr.fwLeave=true;
    } else if(id.group==3 && bytes.size==12 && version==1) {
        ++esr.fwFailures;
        esr.survivingFw=bigsurf::u32(bytes.data);
        controller->setProperty("EmlsrTransitionFailure",bigsurf::u32(bytes.data+8),32);
        controller->setProperty("EmlsrSurvivingFwLink",esr.survivingFw,32);
        if(!bigsurf::u32(bytes.data+4))esr.lost=true;
        else esr.entryFailurePending=true;
    }
    watchdogTimer->setTimeoutMS(0);
}

// The RX callback runs inline during firmware command waits. As in
// iwl_mld_handle_missed_beacon_notif, only two active FW links can request
// an EMLSR exit. The watchdog performs it outside the notification handler.
BeaconLoss ItlMld::beaconNotification(Bytes bytes) {
    if(!ml.emlsr)return missedBeacons(bytes,legacyLink.fwId);
    if(!bytes.data || bytes.size<20)return BeaconLoss::Malformed;
    const auto fwId=bigsurf::u32(bytes.data);
    auto *owner=resources.byLink(fwId);
    if(!owner || !(resources.active&owner->specBit()) || fwId==esr.retiringFw ||
       (esr.missed && esr.survivor==esr.beaconExit.kept && owner->specId==esr.beaconExit.dropped))
        return BeaconLoss::Unrelated;

    const auto result=missedBeacons(bytes,fwId);
    const auto consecutive=bigsurf::u32(bytes.data+8);
    if(consecutive>=19 || esr.missed || !partner.added)return result;
    auto *other=resources.byLink(bigsurf::u32(bytes.data+12));
    if(!other || other==owner || other->fwId==esr.retiringFw || !(resources.active&other->specBit()))return result;
    const bool both=consecutive>=5 && bigsurf::u32(bytes.data+16)>=5;
    const bool changed=esr.reportedElsewhere&owner->specBit();
    if(!both && consecutive<(changed?11U:15U))return result;

    const uint8_t keep=both?resources.primaryLink:other->specId;
    const uint8_t drop=keep==owner->specId?other->specId:owner->specId;
    esr.beaconExit={};
    auto &loss=esr.beaconExit;
    loss.dropped=drop;loss.kept=keep;
    loss.beaconMs=esr.lastBeacon[drop];loss.payloadMs=esr.lastPayload[drop];
    loss.indicationMs=monotonicMilliseconds();
    esr.missed=true;esr.survivor=keep;
    watchdogTimer->setTimeoutMS(0);
    return result;
}

void ItlMld::serviceEmlsr() {
    if(!ml.selected || !ml.emlsr || esr.changing || policyBlocked())return;
    const uint64_t now=monotonicMilliseconds();
    const bool dual=partner.added;
    // An OMN failure may arrive in the RX dispatch that acknowledges ACTIVE.
    // Resolve the firmware ID after the command handler commits its mapping.
    if(esr.entryFailurePending){
        esr.entryFailurePending=false;
        auto *surviving=resources.byLink(esr.survivingFw);
        if(!surviving || !surviving->stationAdded || !(resources.active&surviving->specBit()))esr.lost=true;
        else if(dual)esr.survivor=surviving->specId;
        else esr.prevent(Emlsr::EntryFailure,now);
    }
    if(esr.lost) {
        BSSupplicantDisconnected loss={};loss.reason=4;loss.source=2;
        memcpy(loss.peer,externalAssociation.request().bssid,6);
        connectionLost(loss,externalAssociation.request().frequency);return;
    }
    esr.sample(now);
    if(dual) {
        const auto &a=legacyLink.negotiation.chandef,&b=partner.negotiation.chandef;
        const uint32_t reason=esr.csa?Emlsr::ChannelSwitch:esr.missed?Emlsr::MissedBeacon:esr.survivor!=MldLink::Invalid?Emlsr::EntryFailure:
            btLeave?Emlsr::Bluetooth:esr.fwLeave?Emlsr::FirmwareLeave:!esr.traffic?Emlsr::Throughput:
            esr.secondaryIdle?Emlsr::Usage:esr.primaryQbss>=0 && Emlsr::channelLoad(a.band,esr.primaryQbss,esr.ownLoad)<5?Emlsr::Load:
            btActive && (a.band==ht::Band::Ghz24 || b.band==ht::Band::Ghz24)?Emlsr::Bluetooth:
            (legacyLink.signal.average()<-72 || partner.signal.average()<-72)?Emlsr::Signal:
            (esr.csa || !partnerNode.ni_chan->ic_flags)?Emlsr::ChannelSwitch:0;
        if(reason){
            esr.reasons=reason;esr.prevent(reason,now);
            if(reason==Emlsr::Bluetooth && !btActive)esr.retry=esr.nextScan=0;
            btLeave=false;esr.csa=esr.fwLeave=false;
            const auto result=changeEmlsr(false);
            esr.survivor=esr.quiet=MldLink::Invalid;
            if(result==Error::None && reason==Emlsr::Bluetooth)publishMlEdge("MlLastBluetoothExit");
        }
        return;
    }
    btLeave=false;
    const uint16_t usable=ml.info.accepted&~(ml.info.disabled|ml.regulatory|ml.awaitingKeys|ml.removing);
    if(!authorized() || !(usable&~legacyLink.specBit()))return;
    if(!esr.traffic || now<esr.retry){esr.reasons=!esr.traffic?Emlsr::Throughput:Emlsr::Prevention;return;}
    if(esr.survey || scanning || scanQueued)return;
    if(!esr.select) {
        if(now<esr.nextScan)return;
        // Only the affiliated frequencies participate. The ordinary UMAC
        // split-scan path applies MCC and passive-channel constraints.
        externalScan={};externalProbe={};
        externalScan.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(externalScan.lease),supplicantChannel.generation()};
        for(unsigned id=0;id<BS_ML_LINKS;++id)if(usable&(1U<<id)) {
            unsigned i=0;while(i<externalScan.frequencyCount && externalScan.frequencies[i]!=ml.info.links[id].frequency)++i;
            if(i==externalScan.frequencyCount)externalScan.frequencies[externalScan.frequencyCount++]=ml.info.links[id].frequency;
        }
        esr.survey=true;esr.scanStart=now;esr.nextScan=now+30000;
        const auto result=scan();
        if(result!=Error::None){esr.survey=false;esr.lastError=static_cast<unsigned>(result);}
        return;
    }
    esr.select=false;
    const auto &request=externalAssociation.request();
    auto observation=[&](unsigned id){
        const auto &bss=ml.info.links[id];
        const auto *e=selectedBss(bss.bssid,bss.frequency,request.ssid,request.ssidLength,RoamCandidates::Use::Affiliate);
        return e && roamCandidates.measuredThisScan(*e) && e->seen>=esr.scanStart && now-esr.scanStart<=5000 && !e->mlProfile &&
               MlAssociation::matches(ml.info.ap,id,{e->frame+36,e->length-36})?e:nullptr;
    };
    const auto *a=observation(legacyLink.specId);
    esr.reasons=Emlsr::Stale;
    if(!a)return;
    const auto &primary=legacyLink.negotiation.chandef;
    esr.primaryQbss=Emlsr::beaconLoad({a->frame+36,a->length-36});
    const unsigned primaryGrade=Emlsr::grade(legacyLink.negotiation,a->energy,{a->frame+36,a->length-36},esr.ownLoad);
    unsigned best=primaryGrade,bestId=0;
    bool handoff=false;
    const RoamCandidates::Entry *selected=nullptr;
    for(unsigned id=0;id<BS_ML_LINKS;++id){
        if(id==legacyLink.specId || !(usable&(1U<<id)))continue;
        const auto *b=observation(id);if(!b)continue;
        const auto &c=ml.partners[id].chandef;
        if(!ml.partners[id].peer.eht || !c.eht || c.control!=b->channel)continue;
        // Recompute against today's MCC and beacon. A narrower permitted
        // chandef cannot activate the wider association-time PHY.
        selectCapabilities(partner.negotiation,{b->frame+36,b->length-36},b->channel,c.band);
        const auto &allowed=partner.negotiation.chandef;
        if(!allowed.eht || allowed.width<c.width || (allowed.width==c.width &&
           (allowed.center!=c.center || (allowed.punctured&~c.punctured))))continue;
        const unsigned individual=Emlsr::grade(ml.partners[id],b->energy,{b->frame+36,b->length-36});
        const bool switching=RoamCandidates::Switch({a->frame+36,a->length-36}).pending(a->channel,false) ||
            RoamCandidates::Switch({b->frame+36,b->length-36}).pending(b->channel,false);
        const auto blocked=esr.pair(primary,c,a->energy,b->energy,btActive,switching);
        // iwl_mld_channel_load_allows_emlsr requires its highest-graded
        // link to have an assigned PHY. Move there alone first if needed.
        const bool single=individual>primaryGrade;
        if((single && switching) || (!single && blocked)){esr.reasons=blocked;continue;}
        const unsigned grade=single?individual:primaryGrade+individual*Emlsr::channelLoad(primary.band,esr.primaryQbss,esr.ownLoad)/256;
        if(grade>best || (grade==best && !single)){
            selected=b;best=grade;bestId=id;handoff=single;
        }
    }
    if(!selected)return;
    esr.reasons=0;
    if(!prepareAffiliate(bestId,selected))return;
    const RoamCandidates::Entry *observed[]={a,selected};
    for(const auto *entry:observed){
        const unsigned reporter=entry==a?legacyLink.specId:bestId;
        MultiLinkScan::parameterChanges({entry->frame+36,entry->length-36},ml.info.ap.address,reporter,
            [&](unsigned id,uint8_t count){esr.reported(id,reporter,count);});
    }
    const auto result=changeEmlsr(true,handoff);
    if(result!=Error::None)esr.prevent(Emlsr::EntryFailure,now);
    else {
        esr.entered=handoff?0:now;esr.lastError=0;
        if(handoff)esr.nextScan=now+5000;
        resources.primaryLink=legacyLink.specId;
        publishOwnership(authorized());
    }
}
