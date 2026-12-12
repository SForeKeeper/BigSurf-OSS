// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "SixGhz.hpp"
#include "MlScanInfo.h"
namespace bigsurf {
// One command-gate-owned BSS image feeds both the SME and its eventual
// authentication. GP2 is firmware time; expiry uses the host monotonic clock.
class RoamCandidates {
public:
    static constexpr unsigned Slots=BS_SUPPLICANT_MAX_SCAN_BSS,Capacity=BS_SUPPLICANT_MAX_FRAME;
    static constexpr uint64_t LifetimeMs=30000; // cfg80211 IEEE80211_SCAN_RESULT_EXPIRE
    enum class Use { Single, Association, Affiliate };
    struct Entry {
        uint8_t frame[Capacity];
        uint32_t length,frequency,tstamp;
        uint8_t channel,energy,profileIndex,transmitter[6],dtimPeriod;
        bool ml, mlProfile, mldOnly, beaconSwitch,probeSwitch,beaconEcsa,stuckEcsa,connected;
        uint64_t order,seen,measuredOrder;
    };
    using Allocate=void *(*)(size_t);
    using Release=void (*)(void *,size_t);
    RoamCandidates(Allocate allocate,Release release):allocate_(allocate),release_(release) {}
    ~RoamCandidates(){reset();}
    RoamCandidates(const RoamCandidates &)=delete;
    RoamCandidates &operator=(const RoamCandidates &)=delete;
    void reset() {
        while(count_)release_(entries_[--count_],sizeof(Entry));
        order_=scanStart_=0;
    }
    void beginScan() {scanStart_=order_;}
    bool measuredThisScan(const Entry &entry) const {return entry.measuredOrder>scanStart_;}

    static bool same(const uint8_t *a,const uint8_t *b,size_t n) {
        for(size_t i=0;i<n;++i)if(a[i]!=b[i])return false;
        return true;
    }
    static bool admitted(Bytes frame,const uint8_t *own,bool sixGhz) {
        static const uint8_t broadcast[]={255,255,255,255,255,255};
        if(!frame.data || frame.size<38 || frame.size>Capacity || (frame.data[1]&~0x38U))return false;
        const bool bcast=same(frame.data+4,broadcast,6);
        return frame.data[0]==0x80?bcast:frame.data[0]==0x50 && (same(frame.data+4,own,6) || (sixGhz && bcast));
    }
    // cfg80211_get_ies_channel_number gives DS Parameter Set precedence over
    // HT Operation. The caller resolves the number within the descriptor band.
    static unsigned primary(Bytes ies,unsigned rx) {
        unsigned ht=rx;
        for(size_t i=0;i+2<=ies.size;) {
            const auto *e=ies.data+i;
            if(e[1]>ies.size-i-2)break;
            if(e[0]==3 && e[1]==1)return e[2];
            if(e[0]==61 && e[1]>=22)ht=e[2];
            i+=2+e[1];
        }
        return ht;
    }
    struct Switch {
        const uint8_t *csa=nullptr,*ecsa=nullptr;
        explicit Switch(Bytes ies) {
            for(size_t i=0;i+2<=ies.size;) {
                const auto *e=ies.data+i;
                if(e[1]>ies.size-i-2)break;
                if(e[0]==37 && e[1]==3 && !csa)csa=e+2;
                if(e[0]==60 && e[1]==4 && !ecsa)ecsa=e+2;
                i+=2+e[1];
            }
        }
        bool pending(unsigned channel,bool ignoreEcsa) const {
            return (csa && csa[2] && (csa[0] || csa[1]!=channel)) ||
                (ecsa && !ignoreEcsa && ecsa[3] && (ecsa[0] || ecsa[2]!=channel));
        }
    };
    static uint64_t tsf(const uint8_t *frame) {
        return uint64_t(u32(frame+28))<<32 | u32(frame+24);
    }
    // The first observations of this scan have already been advertised.
    // Evict an older scan's entry first, or drop the excess observation.
    const Entry *observe(Bytes frame,unsigned frequency,uint8_t channel,uint8_t energy,
                         uint32_t tstamp,uint64_t now,bool onChannel,bool connected,uint8_t index=0,uint32_t mlFlags=0,bool mldOnly=false) {
        six::Beacon beacon;
        if(frame.size>Capacity || !channel || !beacon.parse(frame,mlFlags && frequency>=5955))return nullptr;
        const bool mlProfile=mlFlags&BS_SCAN_ML_PROFILE;
        Entry *slot=lookup(beacon.bssid,frequency);
        bool existing=slot && now-slot->seen<=LifetimeMs;
        // A direct sighting wins for this survey. The SME discards its previous
        // survey on scan2, so a cached sighting from that survey cannot stand
        // in for the newly received profile in the current result set.
        if(existing && mlProfile && !slot->mlProfile && slot->order>scanStart_)return nullptr;
        if(existing && slot->mlProfile!=mlProfile)existing=false;
        if(!slot && count_<Slots) {
            slot=static_cast<Entry *>(allocate_(sizeof(Entry)));
            if(!slot)return nullptr;
            entries_[count_++]=slot;
        } else if(!slot) {
            slot=entries_[0];
            for(unsigned i=1;i<count_;++i)if(entries_[i]->order<slot->order)slot=entries_[i];
            if(slot->order>scanStart_)return nullptr;
        }
        bool hidden=true;
        for(unsigned i=0;i<beacon.ssidLength;++i)if(beacon.ssid[i])hidden=false;
        const bool probe=frame.data[0]==0x50;
        bool keepProbe=false;
        if(existing) {
            six::Beacon old;old.parse({slot->frame,slot->length});
            if(!hidden && (old.ssidLength!=beacon.ssidLength || !same(old.ssid,beacon.ssid,beacon.ssidLength)))existing=false;
            keepProbe=existing && !probe && slot->frame[0]==0x50;
            if(keepProbe && (slot->ml || mlFlags)) {
                // Keep a hidden SSID's named probe only for the same MLD/link.
                // A visible ML beacon supplies a new coherent set of profile
                // IEs to both scan publication and single-link selection.
                BSMlScanInfo before={},after={};
                keepProbe=hidden && slot->ml && mlFlags &&
                    BSMlBssInfo(old.elements.data,old.elements.size,&before) &&
                    BSMlBssInfo(beacon.elements.data,beacon.elements.size,&after) &&
                    before.linkId==after.linkId && same(before.address,after.address,6);
            }
        }
        if(!existing) {
            slot->beaconSwitch=slot->probeSwitch=false;
            slot->beaconEcsa=slot->stuckEcsa=false;
        }
        const Switch move(beacon.elements);
        // cfg80211_check_stuck_ecsa recognizes a repeated mode-1 ECSA to
        // this channel in probe responses a second apart with no beacon ECSA.
        if(probe && existing && slot->frame[0]==0x50 && move.ecsa && !slot->beaconEcsa &&
           move.ecsa[0] && move.ecsa[2]==channel && tsf(frame.data)-tsf(slot->frame)>=1000000) {
            const Switch previous({slot->frame+36,slot->length-36});
            if(previous.ecsa && same(previous.ecsa,move.ecsa,4))slot->stuckEcsa=true;
        }
        if(probe)slot->probeSwitch=move.pending(channel,slot->stuckEcsa);
        else {slot->beaconEcsa=move.ecsa!=nullptr;slot->beaconSwitch=move.pending(channel,false);}
        if(!existing || !probe || beacon.dtimPeriod)slot->dtimPeriod=beacon.dtimPeriod;
        if(!keepProbe) {
            for(size_t i=0;i<frame.size;++i)slot->frame[i]=frame.data[i];
            slot->length=static_cast<uint32_t>(frame.size);
        }
        // cfg80211_update_known_bss refreshes capability and interval even
        // when the primary IEs and their TSF still belong to a probe response.
        for(unsigned i=32;i<36;++i)slot->frame[i]=frame.data[i];
        if(onChannel || !existing)slot->energy=energy;
        slot->frequency=frequency;slot->channel=channel;slot->tstamp=tstamp;
        slot->ml=mlFlags!=0;slot->mlProfile=mlProfile;slot->mldOnly=mldOnly;
        slot->connected=connected;slot->seen=now;slot->order=++order_;
        if(onChannel && energy)slot->measuredOrder=slot->order;
        else if(!existing)slot->measuredOrder=0;
        // A directed response from the profile itself still belongs to
        // the transmitting BSS that supplies its periodic beacons.
        if(index || !existing || !probe) {
            slot->profileIndex=index;
            for(unsigned i=0;i<6;++i)slot->transmitter[i]=frame.data[10+i];
        }
        return slot;
    }
    const Entry *select(const uint8_t *peer,unsigned frequency,const uint8_t *ssid,size_t length,uint64_t now,Use use=Use::Single) const {
        const Entry *e=lookup(peer,frequency);
        if(!e || (e->mldOnly && use!=Use::Affiliate) || now-e->seen>LifetimeMs || e->beaconSwitch || e->probeSwitch)return nullptr;
        six::Beacon beacon;
        if(!beacon.parse({e->frame,e->length},use!=Use::Single && frequency>=5955))return nullptr;
        // A directed response identifies a hidden BSS. A still unnamed
        // observation alone cannot identify the saved network being selected.
        return beacon.ssidLength==length && same(beacon.ssid,ssid,length)?e:nullptr;
    }

    // External SME owns RSN. Fill the same station fields used for a 6 GHz
    // peer from the selected IEs, including the name if this AP was renamed.
    template<class Node,class Channel,class Save>
    static bool materialize(const Entry &entry,Node &node,Channel *channel,Save save,bool mlSix=false) {
        six::Beacon b;
        if(!b.parse({entry.frame,entry.length},mlSix) || !save(b.elements))return false;
        node.ni_chan=channel;
        for(unsigned i=0;i<6;++i)node.ni_bssid[i]=b.bssid[i];
        for(unsigned i=0;i<8;++i)node.ni_tstamp[i]=b.tstamp[i];
        node.ni_intval=b.interval;node.ni_capinfo=b.capabilities;node.ni_dtimperiod=entry.dtimPeriod;
        node.ni_esslen=b.ssidLength;
        for(unsigned i=0;i<b.ssidLength;++i)node.ni_essid[i]=b.ssid[i];
        node.ni_rates.rs_nrates=b.rateCount;
        for(unsigned i=0;i<b.rateCount;++i)node.ni_rates.rs_rates[i]=b.rates[i];
        node.ni_rssi=entry.energy<100?100-entry.energy:0;node.ni_rstamp=entry.tstamp;
        return true;
    }
private:
    Entry *lookup(const uint8_t *bssid,unsigned frequency) const {
        for(unsigned i=0;i<count_;++i) {
            auto *e=entries_[i];
            if(e->frequency==frequency && same(e->frame+16,bssid,6))return e;
        }
        return nullptr;
    }
    Allocate allocate_;
    Release release_;
    Entry *entries_[Slots]={};
    unsigned count_=0;
    uint64_t order_=0,scanStart_=0;
};
// mac80211 ieee80211_rx_bss_info/ieee80211_handle_beacon_sig: an EWMA of the
// current AP's beacon signal (DECLARE_EWMA(beacon_signal, 4, 4)), reported
// once IEEE80211_SIGNAL_AVE_MIN_COUNT beacons have been averaged.
class LinkSignal {
    unsigned long internal_=0;uint32_t count_=0;
public:
    void reset(){internal_=0;count_=0;}
    void beacon(int32_t signalDbm) {
        if(signalDbm>=0 || signalDbm<-127)return;
        const unsigned long value=static_cast<unsigned long>(-signalDbm);
        internal_=internal_?(((internal_<<4)-internal_)+(value<<4))>>4:(value<<4);
        if(count_!=UINT32_MAX)++count_;
    }
    uint32_t count() const {return count_;}
    int32_t average() const {return count_>=4?-static_cast<int32_t>(internal_>>4):0;}
};
static_assert(sizeof(BSSupplicantLink)==40,"link observation ABI");
}
