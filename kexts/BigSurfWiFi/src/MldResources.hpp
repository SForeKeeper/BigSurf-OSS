// SPDX-License-Identifier: BSD-3-Clause
// The command gate owns one station interface. IEEE link numbers index its
// association masks, firmware link IDs index STA_CONFIG's link mask, and
// firmware station IDs index the queue, key and BAID masks.
#pragma once
#include "FirmwareImage.hpp"
#include "ManagementIntegrity.hpp"
#include "Negotiation.hpp"
#include "SupplicantRoam.hpp"
#include "TrafficLoad.hpp"

namespace bigsurf {
struct MldLink {
    static constexpr uint8_t Invalid=0xff;
    uint8_t specId=Invalid,fwId=Invalid,phyId=Invalid,stationId=Invalid;
    uint8_t local[6]={},peer[6]={};
    bool added=false,phyBound=false,stationAdded=false,queuesReady=false;
    ht::Link negotiation;
    LinkSignal signal;
    TrafficLoad load;
    CcmpKeys::Bank groupKeys;
    IntegrityKeys integrityKeys;
    uint8_t profileIndex=0,profileTransmitter[6]={};
    uint16_t specBit() const {return static_cast<uint16_t>(1U<<specId);}
    uint32_t linkBit() const {return 1U<<fwId;}
    uint32_t stationBit() const {return 1U<<stationId;}
};

class MldResources {
    // c107's maximum table sizes. Reservations also obey the running image's
    // TLVs. Registered records live as long as the interface. The v1
    // interface retains its default link and station reservation
    // across firmware restarts, as Linux retains deflink across reconfiguration.
    MldLink *links[4]={},*stations[15]={};
public:
    uint8_t macId=0,local[6]={},peer[6]={};
    uint8_t associationLink=MldLink::Invalid,primaryLink=MldLink::Invalid;
    bool macAdded=false;
    uint16_t aid=0,qosSequence=0,requested=0,accepted=0,active=0;
    CcmpKeys::Bank pairwise;

    MldResources() {pairwise.stationMask=0;}

    // Reserve the namespaces separately, as iwl_mld_allocate_link_fw_id and
    // iwl_mld_allocate_link_sta_fw_id do. The channel context supplies phyId.
    bool reserveLink(MldLink &link,uint8_t specId,uint8_t phyId,const be201::ResourceLimits &limits) {
        if(specId>=15 || link.fwId!=MldLink::Invalid)return false;
        for(auto *entry:links)if(entry && entry->specId==specId)return false;
        for(uint8_t id=0;id<4 && id<limits.links;++id)if(!links[id]) {
            links[id]=&link;link.fwId=id;link.specId=specId;link.phyId=phyId;return true;
        }
        return false;
    }
    bool reserveStation(MldLink &link,const be201::ResourceLimits &limits) {
        if(byLink(link.fwId)!=&link || link.stationId!=MldLink::Invalid)return false;
        for(uint8_t id=0;id<15 && id<limits.stations;++id)if(!stations[id]) {
            stations[id]=&link;link.stationId=id;
            link.groupKeys.stationMask=link.integrityKeys.stationMask=link.stationBit();
            return true;
        }
        return false;
    }
    // Only the temporary affiliate releases its IDs. The interface keeps
    // its original reservation for the next legacy association.
    void release(MldLink &link) {
        if(byStation(link.stationId)==&link)stations[link.stationId]=nullptr;
        if(byLink(link.fwId)==&link)links[link.fwId]=nullptr;
        link.specId=link.stationId=link.fwId=link.phyId=MldLink::Invalid;
        link.added=link.phyBound=link.stationAdded=false;
    }
    // Both station/TLC and RX tables continue to name the surviving IDs
    // when the original association affiliate leaves the active set.
    void adopt(MldLink &primary,MldLink &survivor) {
        primary=survivor;
        links[primary.fwId]=stations[primary.stationId]=&primary;
        survivor.specId=survivor.fwId=survivor.stationId=survivor.phyId=MldLink::Invalid;
        survivor.added=survivor.phyBound=survivor.stationAdded=false;
        survivor.groupKeys.reset();survivor.integrityKeys.reset();
        primary.queuesReady=true;primaryLink=primary.specId;
    }
    MldLink *byLink(unsigned id) const {return id<4?links[id]:nullptr;}
    MldLink *byStation(unsigned id) const {return id<15?stations[id]:nullptr;}
    // A v1 peer has one affiliated BSSID and uses it for both address roles.
    void selectLegacy(MldLink &link,const uint8_t *bssid) {
        for(unsigned i=0;i<6;++i)peer[i]=link.peer[i]=bssid[i];
        requested=link.specBit();associationLink=primaryLink=link.specId;
    }
    void clearAssociation() {
        requested=accepted=active=aid=qosSequence=0;
        associationLink=primaryLink=MldLink::Invalid;
    }
    void stationConfigured(MldLink &link) {
        link.stationAdded=true;pairwise.stationMask|=link.stationBit();
    }
    void stationRemoved(MldLink &link) {
        link.stationAdded=false;pairwise.stationMask&=~link.stationBit();
    }
    void firmwareStopped() {
        clearAssociation();macAdded=false;
        for(auto *link:links)if(link)link->added=link->phyBound=link->stationAdded=link->queuesReady=false;
        pairwise.stationMask=0;
    }
};
}
