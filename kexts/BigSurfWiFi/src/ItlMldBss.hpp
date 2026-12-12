// SPDX-License-Identifier: BSD-3-Clause
// ItlMld command-gate BSS handoff. The host link fixture compiles these
// member bodies with its IOKit, net80211 and firmware boundaries.
const RoamCandidates::Entry *ItlMld::selectedBss(const uint8_t *peer,unsigned freq,const uint8_t *ssid,unsigned length,RoamCandidates::Use use) const {
    const auto *entry=roamCandidates.select(peer,freq,ssid,length,monotonicMilliseconds(),use);
    if(!entry)return nullptr;
    if(SupplicantScan::sixGhzFrequency(freq))return sixBand.usable(entry->channel)?entry:nullptr;
    return scanChannelEnabled(radio.ic_channels,entry->channel)?entry:nullptr;
}

// A checked roam consumes the same gate as scan RX and regulation changes.
// Refusing the target here leaves the associated station and port intact.
Error ItlMld::roamSupplicant(const BSSupplicantRoam &request) {
    if(request.reserved || request.leave.flags!=BS_SUPPLICANT_DEAUTH_ROAM || !request.ssidLength || request.ssidLength>32 ||
       !externalAssociation.associated())return Error::Invalid;
    const auto &current=externalAssociation.request();
    if(current.ssidLength!=request.ssidLength || memcmp(current.ssid,request.ssid,request.ssidLength))
        return Error::NoCandidate;
    if(!selectedBss(request.bssid,request.frequency,request.ssid,request.ssidLength))return Error::NoCandidate;
    return deauthenticateSupplicant(request.leave);
}
void ItlMld::reportScanFrame(Bytes packet,unsigned actual) {
    if(!scanning || !supplicantChannel.bound() || actual>sizeof(txScratch))return;
    const auto observation=SupplicantScan::observe(txScratch,actual,externalAuth.selected(),supplicantChannel.queued());
    if(observation==SupplicantScan::Observation::Ignore)return;
    const bool probeResponse=externalProbe.length && txScratch[0]==0x50;
    if(!esr.survey && observation==SupplicantScan::Observation::Drop && !probeResponse){++supplicantScanDrops;return;}
    const unsigned rx=packet.data[42];
    unsigned channel=rx;
    // #672 the band from the descriptor (iwl_mld_fill_rx_status_band_freq).
    unsigned frequency=six::rxFrequency(packet.data[7],channel);if(!frequency)return;
    const bool sixGhz=SupplicantScan::sixGhzFrequency(frequency);
    const Bytes frame={txScratch,actual};
    if(!RoamCandidates::admitted(frame,radio.ic_myaddr,sixGhz))return;
    if(!sixGhz) {
        if(!scanChannelEnabled(radio.ic_channels,rx))return;
        channel=RoamCandidates::primary({txScratch+36,actual-36},rx);
        if(!channel || (channel<=14)!=(rx<=14) || channel>196) {
            if(rx<=14)return;
            channel=rx;
        }
        if(!scanChannelEnabled(radio.ic_channels,channel))return;
        frequency=radio.ic_channels[channel].ic_freq;
    }
    // cfg80211_parse_colocated_ap: RNRs heard in the 2.4/5 GHz part name
    // the 6 GHz APs the second part probes.
    if(sixScan.pending && !sixGhz && actual>36)sixScan.colocated.parse({txScratch+36,actual-36});
    if(sixGhz && !sixBand.usable(channel))return;
    if(sixGhz)controller->setProperty("Scan6GhzFrames",++sixScan.frames,32);
    const unsigned a=packet.data[40],b=packet.data[41];
    const unsigned energy=!a?b:!b?a:(a<b?a:b);
    const auto now=monotonicMilliseconds();
    // A partner's channel and power limits belong to its own BSS. Its
    // signal was never measured on the reporting AP's receive channel.
    auto publish=[&](Bytes observed,unsigned freq,unsigned ch,uint8_t index,uint32_t flags,bool mldOnly) {
        if(!esr.survey && SupplicantScan::observe(observed.data,observed.size,externalAuth.selected(),supplicantChannel.queued())
           ==SupplicantScan::Observation::Drop){++supplicantScanDrops;return false;}
        const bool profile=flags&BS_SCAN_ML_PROFILE;
        if(SupplicantScan::sixGhzFrequency(freq) && !six::powerTypeValid({observed.data+36,observed.size-36},sixBand,ch)) {
            controller->setProperty("Scan6GhzPowerMismatch",++sixScan.powerMismatch,32);return false;
        }
        const auto *entry=roamCandidates.observe(observed,freq,static_cast<uint8_t>(ch),static_cast<uint8_t>(profile?0:energy),bigsurf::u32(packet.data+44),
                                                 now,!profile && ch==rx,externalAssociation.associated(),index,flags,mldOnly);
        // A 6 GHz HE BSS may omit legacy rates required by net80211.
        // Its complete IEs can still be returned as a discovery result.
        if(!entry && profile && ProfileElements::find({observed.data+36,observed.size-36},1))return false;
        if(!entry && !flags){++supplicantScanDrops;return false;}
        // Publish the same effective image single-link authentication reads.
        if(esr.survey)return entry!=nullptr;
        const Bytes result=entry?Bytes{entry->frame,entry->length}:observed;
        const int signal=profile?-127:entry && entry->energy?-int(entry->energy):energy?-int(energy):-127;
        if(supplicantChannel.offer(BS_SUPPLICANT_EVENT_SCAN_FRAME,result.data,result.size,freq,flags,signal))return true;
        ++supplicantScanDrops;return false;
    };
    auto report=[&](Bytes observed,uint8_t index) {
        // hostapd_gen_probe_resp uses the transmitting BSSID on air. For a
        // nontransmitted target, match the reconstructed BSSID or the explicit
        // AP MLD ID requested through its transmitter.
        const auto *bssidIndex=ProfileElements::find({observed.data+36,observed.size-36},85);
        const unsigned mlIndex=bssidIndex && bssidIndex[1]?bssidIndex[2]:index;
        const unsigned apId=externalProbe.ie[3]==17?externalProbe.ie[6]:0;
        const bool reply=probeResponse && frequency==externalScan.frequencies[0] &&
            (!apId || mlIndex==apId) &&
            (!memcmp(observed.data+16,externalProbe.bssid,6) ||
             (apId && !memcmp(frame.data+16,externalProbe.bssid,6)));
        if(reply && !mlResponseSeen) {
            mlResponseSeen=true;
            controller->setProperty("ScanMlResponseSeen",true);
        }
        const bool reported=multiLinkScan.profiles(observed,frequency,mlIndex,[&](uint16_t hints,unsigned link) {
            publish(observed,frequency,channel,index,BS_SCAN_ML_REPORTER|hints|(link<<BS_SCAN_ML_REPORTING_SHIFT),false);
        },[&](Bytes partnerFrame,unsigned freq,unsigned reporter,unsigned id,bool mldOnly) {
            unsigned ch;
            if(SupplicantScan::sixGhzFrequency(freq)) {
                ch=six::channelOf(freq);
                if(!sixBand.usable(ch))return;
            } else {
                ch=freq==2484?14:freq<2500?(freq-2407)/5:(freq-5000)/5;
                if(!scanChannelEnabled(radio.ic_channels,ch))return;
            }
            const bool offered=publish(partnerFrame,freq,ch,0,BS_SCAN_ML_PROFILE|(reporter<<BS_SCAN_ML_REPORTING_SHIFT),mldOnly);
            if(offered && reply) {
                mlResponseLinks|=static_cast<uint16_t>(1U<<id);
                controller->setProperty("ScanMlResponseLinks",mlResponseLinks,16);
            }
        });
        if(!reported)publish(observed,frequency,channel,index,0,false);
    };
    report(frame,0);
    multipleBssid.profiles(frame,report);
}
Error ItlMld::authenticateSupplicant(const BSSupplicantAuth &request,const BSMlPeer *ap) {
    SupplicantOperation operation(this);
    if(!supplicantChannel.bound())return Error::NotReady;
    if(!SupplicantAuth::valid(request,radio.ic_myaddr))return Error::Invalid;
    if(!enabled){const auto result=activateRuntime(true);if(result!=Error::None)return result;}
    if(policyBlocked())return Error::Busy;
    if(scanning || scanQueued || management.pending() || externalAssociation.active())return Error::Busy;
    const bool first=!externalAuth.selected();
    if(ap && (ap->reserved || ap->id>=BS_ML_LINKS))return Error::Invalid;
    if(!first && (bool(ap)!=ml.selected || (ap && (ap->id!=ml.info.ap.id || memcmp(ap->address,ml.info.ap.address,6)))))return Error::Invalid;
    const bool sixGhz=SupplicantScan::sixGhzFrequency(request.frequency);
    auto *node=radio.ic_bss;
    if(first) {
        if(legacyLink.queuesReady)return Error::Busy;
        const auto *entry=selectedBss(request.bssid,request.frequency,request.ssid,request.ssidLength,
            ap?RoamCandidates::Use::Association:RoamCandidates::Use::Single);
        if(!entry || !node)return Error::NoCandidate;
        if(ap && (!entry->ml || !MlAssociation::matches(*ap,ap->id,{entry->frame+36,entry->length-36})))return Error::NoCandidate;
        auto *channel=sixGhz?&sixChannels[six::indexOf(entry->channel)]:&radio.ic_channels[entry->channel];
        auto *candidate=ieee80211_find_node(&radio,request.bssid);
        if(!candidate)candidate=ieee80211_alloc_node(&radio,request.bssid);
        if(!candidate)return Error::NoCandidate;
        auto save=[&](Bytes ies) {
            if(!ieee80211_save_ie_tlv(ies.data,&candidate->ni_rsnie_tlv,&candidate->ni_rsnie_tlv_len,
                                      static_cast<uint32_t>(ies.size)))return true;
            candidate->ni_rsnie_tlv_len=0;return false;
        };
        if(!RoamCandidates::materialize(*entry,*candidate,channel,save,ap && sixGhz))return Error::NoCandidate;
        // itlwm's node_copy silently drops the IE block on allocation failure.
        // Complete both copies before staging auth or creating a station.
        radio.ic_node_copy(&radio,node,candidate);
        if(!node->ni_rsnie_tlv || node->ni_rsnie_tlv_len!=candidate->ni_rsnie_tlv_len)return Error::NoCandidate;
        legacyLink.profileIndex=entry->profileIndex;memcpy(legacyLink.profileTransmitter,entry->transmitter,6);
        if(sixGhz) {
            // mlme.c ieee80211_determine_chan_mode "Rejecting non-HE 6/7 GHz
            // connection": ieee80211_mgd_auth fails (-EINVAL) before any
            // authentication state exists.
            negotiate(node,six::channelOf(request.frequency),ht::Band::Ghz6);
            if(legacyLink.negotiation.refused()) {
                legacyLink.negotiation.reset();controller->setProperty("Link6GhzRefusals",++sixRefusals,32);
                return Error::NoCandidate;
            }
        }
        // mac80211 determines the connection mode and chandef from the scanned
        // beacon/probe elements before authentication (net80211 keeps them
        // in ni_rsnie_tlv), against our SKU and the applied MCC widths. A 6
        // GHz chandef was chosen above from the same elements.
        unsigned control=0;ht::Band band=ht::Band::Ghz24;
        if(!sixGhz && nodeChannel(node,control,band))negotiate(node,control,band);
        radio.ic_curmode=ieee80211_chan2mode(&radio,node->ni_chan);
        ieee80211_fix_rate(&radio,node,IEEE80211_F_DOSORT|IEEE80211_F_DOFRATE|IEEE80211_F_DONEGO|IEEE80211_F_DODEL);
        if(!node->ni_rates.rs_nrates)return Error::NoCandidate;
        if(entry->connected)controller->setProperty("RoamCandidateReplays",++roamReplays,32);
    }
    auto result=externalAuth.stage(request,radio.ic_myaddr);if(result!=Error::None)return result;
    if(first && ap) {
        ml.select(*ap,resources.local);
        BSMlScanInfo scanned={};
        ml.emlsr=nonCdb && BSMlBssInfo(node->ni_rsnie_tlv,node->ni_rsnie_tlv_len,&scanned) &&
                 scanned.hasEml && (scanned.eml&1);
        supplicantChannel.associationLink(ap->id+1U);
    }
    externalAuthTicks=30;ensureFastWatchdog();
    if(first) {
        node->ni_esslen=request.ssidLength;memcpy(node->ni_essid,request.ssid,request.ssidLength);
        node->ni_port_valid=0;node->ni_flags&=~static_cast<uint32_t>(IEEE80211_NODE_TXRXPROT);
        radio.ic_des_esslen=request.ssidLength;memcpy(radio.ic_des_essid,request.ssid,request.ssidLength);
        radio.ic_state=IEEE80211_S_AUTH;radio.ic_mgt_timer=0;
        stateTimer->cancelTimeout();requested=IEEE80211_S_AUTH;
        result=authenticate(); // Wait for real protection-start notification.
    } else if(externalAuth.ready()) {
        // Linux mac80211 calls mgd_prepare_tx before every authentication
        // frame (SAE commit and confirm), and iwlmld re-schedules session
        // protection when the previous window has ended (mac80211.c
        // iwl_mld_mac80211_mgd_prepare_tx). Re-arm and send on Started.
        result=sessionAmple()?Error::None:protectSession(false);
        if(result==Error::None)result=transmitSupplicantAuth();
    }
    if(result!=Error::None)fail(result);
    return result;
}
