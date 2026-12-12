// SPDX-License-Identifier: BSD-3-Clause
// AP setup-set changes run on the controller gate. RX validates the response
// and records timers. Firmware resource changes run outside RX command waits.
Error ItlMld::buildMlProfile(unsigned id,const BSMlCandidate &c,Bytes extra,bool restore,const BSSupplicantAssociate &request) {
    const auto *entry=selectedBss(c.bssid,c.frequency,request.ssid,request.ssidLength,RoamCandidates::Use::Affiliate);
    if(!entry || !entry->ml || !MlAssociation::matches(ml.info.ap,id,{entry->frame+36,entry->length-36}))return Error::NoCandidate;
    six::Beacon b;
    const bool sixGhz=SupplicantScan::sixGhzFrequency(c.frequency);
    if(!b.parse({entry->frame,entry->length},sixGhz))return Error::NoCandidate;
    const auto band=sixGhz?ht::Band::Ghz6:entry->channel<=14?ht::Band::Ghz24:ht::Band::Ghz5;
    ml.binding[id].save(b.interval,entry->dtimPeriod,{b.rates,b.rateCount},entry->profileIndex,entry->transmitter);
    auto &negotiated=ml.partners[id];
    selectCapabilities(negotiated,b.elements,entry->channel,band);
    const uint16_t capability=1|(b.capabilities&(0x20|0x400))|(request.security?16:0)|
        (SupplicantAssociation::radioMeasurement(request)?b.capabilities&0x1000:0);
    uint8_t rates[12];size_t count=0;
    const auto &localRates=radio.ic_sup_rates[band==ht::Band::Ghz24?IEEE80211_MODE_11G:IEEE80211_MODE_11A];
    for(unsigned i=0;i<localRates.rs_nrates && count<sizeof(rates);++i) {
        for(unsigned j=0;j<b.rateCount;++j)if((localRates.rs_rates[i]&127)==(b.rates[j]&127)) {
            rates[count++]=b.rates[j];break;
        }
    }
    if(!negotiated.request.ehtBytes().size || !ml.profile(id,capability,{rates,count},
       negotiated.request,legacyLink.negotiation.request,{extra.data,extra.size},
       !restore && radio.ic_bss->ni_rates.rs_nrates>8,restore))return Error::Invalid;
    return Error::None;
}

bool ItlMld::prepareAffiliate(unsigned bestId,const RoamCandidates::Entry *selected) {
    const auto &profile=ml.info.links[bestId];const auto &c=ml.partners[bestId].chandef;
    auto *channel=c.band==ht::Band::Ghz6?&sixChannels[six::indexOf(c.control)]:&radio.ic_channels[c.control];
    auto &bss=ml.binding[bestId];
    if(selected) {
        if(!RoamCandidates::materialize(*selected,partnerNode,channel,[](Bytes){return true;},c.band==ht::Band::Ghz6))return false;
        bss.save(partnerNode.ni_intval,partnerNode.ni_dtimperiod,{partnerNode.ni_rates.rs_rates,partnerNode.ni_rates.rs_nrates},
                 selected->profileIndex,selected->transmitter);
    } else {
        if(!bss.rateCount || !channel->ic_flags)return false;
        partnerNode.ni_chan=channel;partnerNode.ni_intval=bss.interval;partnerNode.ni_dtimperiod=bss.dtim;
        partnerNode.ni_rates.rs_nrates=bss.rateCount;
        memcpy(partnerNode.ni_rates.rs_rates,bss.rates,bss.rateCount);memcpy(partnerNode.ni_bssid,profile.bssid,6);
    }
    const auto limits=transport->resourceLimits();
    if(!resources.reserveLink(partner,static_cast<uint8_t>(bestId),legacyLink.phyId^1,limits) || !resources.reserveStation(partner,limits)){
        resources.release(partner);esr.lastError=static_cast<unsigned>(Error::NoMemory);return false;
    }
    partner.negotiation=ml.partners[bestId];partner.negotiation.authorizedRates=true;
    partnerNode.ni_capinfo=profile.capabilities;
    memcpy(partner.peer,profile.bssid,6);memcpy(partner.local,profile.local,6);
    partner.profileIndex=bss.profileIndex;memcpy(partner.profileTransmitter,bss.transmitter,6);
    partner.signal.reset();
    return true;
}

// PROFILE_NOTIF v1 uses two 3-by-2 loss matrices. Latch a rising edge until
// the watchdog can leave EMLSR, even if idle arrives in the same RX batch.
void ItlMld::bluetoothProfile(Bytes bytes) {
    if(bytes.size!=12)return;
    bool active=false;
    for(size_t i=0;i<bytes.size;++i)active|=bytes.data[i]!=0;
    if(active==btActive)return;
    btActive=active;
    if(!ml.emlsr)return;
    if(active && partner.added && (legacyLink.negotiation.chandef.band==ht::Band::Ghz24 ||
                                   partner.negotiation.chandef.band==ht::Band::Ghz24))btLeave=true;
    if(!active) {
        esr.nextScan=0;
        if(esr.lastExit==Emlsr::Bluetooth)esr.retry=0;
    }
    if(!active)publishMlEdge("MlLastBluetoothIdle");
    watchdogTimer->setTimeoutMS(0);
}

// ieee80211_ml_reconf_work switches the active set before publishing the
// reduced setup. A regulatory change only excludes the affected chandef.
bool ItlMld::serviceMlRemoval(uint16_t excluded,bool removeSetup) {
    SupplicantOperation operation(this);
    const uint16_t usable=ml.info.accepted&~(excluded|ml.info.disabled|ml.regulatory|ml.awaitingKeys);
    if(!usable)return false;
    if(resources.active&excluded) {
        if(partner.added) {
            esr.survivor=(partner.specBit()&usable) && !(legacyLink.specBit()&usable)?partner.specId:legacyLink.specId;
            const auto result=changeEmlsr(false);
            esr.survivor=MldLink::Invalid;
            if(result!=Error::None || lossPending)return false;
        }
        if(!(legacyLink.specBit()&usable)) {
            const auto keep=static_cast<unsigned>(__builtin_ctz(unsigned(usable)));
            if(!prepareAffiliate(keep,nullptr) || changeEmlsr(true,true)!=Error::None)return false;
        }
    } else if(removeSetup && powerConfigured && command(MacPowerTable,&activeMacPower,sizeof(activeMacPower))!=Error::None)return false;
    if(!enabled || lossPending)return false;
    if(removeSetup) {
        for(unsigned id=0;id<BS_ML_LINKS;++id)if(excluded&(1U<<id))mlKeys.removeSetup(id);
        ml.removed|=excluded;ml.removing=0;ml.removeAt=0;ml.awaitingKeys&=~excluded;
        resources.accepted=ml.info.accepted&=~excluded;
        ml.info.disabled&=~excluded;ml.info.tidLinks&=~excluded;
        if(excluded&(1U<<ml.info.ap.id))ml.info.ap.id=legacyLink.specId;
        if(!queueMlChange(BS_SUPPLICANT_EVENT_LINK_REMOVED,excluded,{}))return false;
        publishMlEdge("MlLastRemoval");
    }
    publishOwnership(authorized());
    return true;
}

bool ItlMld::applyMlRegulatory() {
    ht::Permission table[197];ht::Policy policy;
    channelPermissions(table,policy,ht::Band::Ghz6);
    ml.regulatory=0;
    for(unsigned id=0;id<BS_ML_LINKS;++id) {
        if(!(ml.info.accepted&(1U<<id)))continue;
        const auto &c=id==legacyLink.specId?legacyLink.negotiation.chandef:ml.partners[id].chandef;
        if(policy.no11be || policy.no11ax || !ht::usable(c,table,sixPermissions,policy.puncturing))
            ml.regulatory|=1U<<id;
    }
    return serviceMlRemoval(ml.regulatory,false);
}

// Only the service holding this association cookie may restore a previously
// removed affiliate. Rebuild its complete STA profile from the current BSS.
Error ItlMld::restoreMlLink(const BSMlRestore &request) {
    SupplicantOperation operation(this);
    const unsigned id=request.linkId;
    if(!ml.reconfig || !ml.peerSetup || !authorized() || !keys.managementKey() || id>=BS_ML_LINKS ||
       request.query.cookie!=ml.info.query.cookie || request.query.lease.generation!=ml.info.query.lease.generation ||
       request.reserved[0] || request.reserved[1] || !(ml.removed&(1U<<id)))return Error::Invalid;
    if(ml.adding!=BS_ML_LINKS || ml.setupTx || management.pending() || esr.changing)return Error::Busy;
    const auto &link=ml.info.links[id];
    if(!SupplicantScan::validFrequency(request.frequency) || memcmp(request.bssid,link.bssid,6))return Error::Invalid;
    BSMlCandidate candidate={};candidate.frequency=request.frequency;memcpy(candidate.bssid,link.bssid,6);
    auto result=buildMlProfile(id,candidate,{},true,externalAssociation.request());
    if(result!=Error::None)return result;
    const auto mle=ml.requestElement();
    if(!mle.size || mle.size+27>BS_SUPPLICANT_MAX_TX_FRAME)return Error::Invalid;
    memset(txScratch,0,27);
    txScratch[0]=0xd0;txScratch[1]=0x40;
    memcpy(txScratch+4,resources.peer,6);memcpy(txScratch+10,resources.local,6);memcpy(txScratch+16,resources.peer,6);
    put16(txScratch+22,static_cast<uint16_t>(radio.ic_bss->ni_txseq++<<4));
    txScratch[24]=37;txScratch[25]=11;txScratch[26]=++ml.token;
    memcpy(txScratch+27,mle.data,mle.size);
    ml.adding=static_cast<uint8_t>(id);ml.addingFrequency=request.frequency;ml.setupTx=true;ml.responseBy=monotonicMilliseconds()+100;
    result=management.transmit({txScratch,27+mle.size},false,24);
    if(result!=Error::None) {
        ml.adding=BS_ML_LINKS;ml.setupTx=false;ml.responseBy=0;
        // kickTx can fail after the queue ledger has reserved the descriptor.
        if(result!=Error::Busy && result!=Error::Invalid)fail(result);
    }
    else armWatchdog();
    return result;
}

// Only verified unicast CCMP can change the accepted set. A matching
// response with contradictory status leaves the peer's setup indeterminate.
void ItlMld::setupResponse(Bytes frame,unsigned reporter,bool verified) {
    if(!verified || ml.adding==BS_ML_LINKS || frame.size<27 || (frame.data[4]&1) || frame.data[26]!=ml.token)return;
    const unsigned id=ml.adding;
    ml.responseBy=0;ml.adding=BS_ML_LINKS;
    if(frame.size<31 || frame.data[27]!=1 || (frame.data[28]&15)!=id)esr.lost=true;
    else if(bigsurf::u16(frame.data+29))ml.info.links[id].status=bigsurf::u16(frame.data+29);
    else {
        const size_t start=frame.size>=32?32U+frame.data[31]:0;
        if(!start || start>frame.size || !frame.data[31] ||
           !ml.response({frame.data+start,frame.size-start},ml.info.aid,ownCapabilities(),id,reporter))esr.lost=true;
        else {
            ml.info.links[id].frequency=ml.addingFrequency;
            resources.accepted=ml.info.accepted;ml.refreshPower=true;
            if(!queueMlChange(BS_SUPPLICANT_EVENT_LINK_SETUP,1U<<id,{frame.data+27,frame.size-27}))esr.lost=true;
        }
    }
    publishOwnership(authorized());watchdogTimer->setTimeoutMS(0);
}

void ItlMld::channelPermissions(ht::Permission *table,ht::Policy &policy,ht::Band band) {
    for(unsigned i=0;i<51 && i<nvm.count;++i) {
        const unsigned number=channelNumbers[i];
        table[number]=ht::permission(number,i,regulatoryWidths.valid?regulatoryWidths.flags[i]:nvm.channels[i],
            radio.ic_channels[number].ic_flags!=0,
            regulatoryWidths.valid?regulatoryWidths.capabilities:ht::RegulatoryAllow80|ht::RegulatoryAllow160);
    }
    policy.no11ax=regulatoryWidths.valid && (regulatoryWidths.capabilities&ht::RegulatoryNo11ax);
    policy.no11be=regulatoryWidths.valid && (regulatoryWidths.capabilities&ht::RegulatoryNo11be);
    policy.puncturing=regulatoryWidths.puncturing();
    // #673 ieee80211_put_reg_conn: the regulatory connectivity element
    // while some 6 GHz channel is open (never under a closed map).
    policy.sixAvailable=sixBand.enabledCount()>0;policy.sixAfc=sixBand.afcClient();
    if(band==ht::Band::Ghz6) {
        // #673 the 6 GHz rules of the applied map (the NVM before one); the
        // 2.4/5 GHz table above does not apply to 6 GHz channel numbers.
        six::permissions(sixBand,regulatoryWidths.valid?regulatoryWidths.flags:nvm.channels,
            regulatoryWidths.valid?ht::Regulatory::Count:nvm.count,
            regulatoryWidths.valid?regulatoryWidths.capabilities:ht::RegulatoryAllow80|ht::RegulatoryAllow160|ht::RegulatoryAllow320,
            sixPermissions);
        policy.sixGhz=true;policy.six=sixPermissions;
    }
}

// A quiet CSA prohibits transmissions on its announcing link until the
// gate removes that PHY. The other affiliate retains its keys and queues.
void ItlMld::observeMlSwitch(Bytes ies,unsigned channel,const MldLink &reporter) {
    const RoamCandidates::Switch move(ies);
    if(!move.pending(channel,false))return;
    esr.csa=true;
    if((move.csa && move.csa[0]) || (move.ecsa && move.ecsa[0])) {
        esr.quiet=reporter.specId;
        esr.survivor=reporter.specId==partner.specId?legacyLink.specId:partner.specId;
    }
    watchdogTimer->setTimeoutMS(0);
}

bool ItlMld::queueMlChange(unsigned kind,unsigned links,Bytes responseBody) {
    const BSMlChange snapshot={ml.info.query.cookie,ml.info.accepted,ml.info.tidLinks,
                               ml.info.disabled,ml.info.ap.id,0};
    if(responseBody.size>sizeof(txScratch)-sizeof(snapshot))return false;
    memcpy(txScratch,&snapshot,sizeof(snapshot));
    if(responseBody.size)memcpy(txScratch+sizeof(snapshot),responseBody.data,responseBody.size);
    const size_t length=sizeof(snapshot)+responseBody.size;
    const unsigned frequency=kind==BS_SUPPLICANT_EVENT_LINK_SETUP?ml.addingFrequency:0;
    const bool queued=supplicantChannel.push(kind,txScratch,length,frequency,links);
    bzero(txScratch,length);
    return queued;
}

// Retain the edge across the next scan or power-down so the readout names
// the firmware generation, active PHYs and acknowledged MAC policy together.
void ItlMld::publishMlEdge(const char *name) {
    const unsigned phys=(legacyLink.phyBound?1U<<legacyLink.phyId:0U)|(partner.phyBound?1U<<partner.phyId:0U);
    char value[180];
    snprintf(value,sizeof(value),"generation=%llu accepted=%x active=%x phys=%x primary=%u macPowerFlags=%x ptkGeneration=%u",
             static_cast<unsigned long long>(supplicantChannel.generation()),ml.info.accepted,resources.active,
             phys,resources.primaryLink,activeMacPower.flags,mlKeys.owners.ptkGeneration);
    controller->setProperty(name,value);
}
