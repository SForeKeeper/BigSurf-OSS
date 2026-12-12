// SPDX-License-Identifier: BSD-3-Clause
// Selection policy for the BE201 station. The work loop feeds firmware PHY
// statistics, traffic completions and fresh scan observations into this state.
#pragma once
#include "Negotiation.hpp"
#include "ProfileElements.hpp"

namespace bigsurf {
struct Emlsr {
    enum Reason:uint32_t {Throughput=1,Load=2,Signal=4,SameBand=8,Bluetooth=16,
        ChannelSwitch=32,Stale=64,Prevention=128,FirmwareLeave=256,EntryFailure=512,Usage=1024,MissedBeacon=2048};
    uint32_t reasons=Throughput,lastExit=0,lastError=0,fwFailures=0,externalLoad=0,ownLoad=0;
    uint32_t rx[2]={},tx[2]={},windowRx[2]={},windowTx[2]={};
    uint64_t delivered[15]={},window=0,entered=0,lastExitMs=0,retry=0,nextScan=0,scanStart=0;
    unsigned repeats=0;
    uint32_t survivingFw=0;
    bool entryFailurePending=false;
    uint32_t baStations[8]={};
    uint16_t knownCount=0,reportedElsewhere=0;
    uint8_t changeCount[15]={};
    // Indexed by IEEE link, so adopting the partner cannot change the
    // meaning of a timestamp. All times use the host monotonic millisecond clock.
    uint64_t lastBeacon[15]={},lastPayload[15]={};
    struct BeaconExit {
        uint8_t dropped=0xff,kept=0xff;
        uint64_t beaconMs=0,payloadMs=0,indicationMs=0,removedMs=0,survivorPayloadMs=0;
    } beaconExit;
    uint8_t retiringFw=0xff;
    bool missed=false;
    void reported(unsigned id,unsigned reporter,uint8_t count) {
        const auto bit=static_cast<uint16_t>(1U<<id);
        if(id==reporter)reportedElsewhere&=~bit;
        else if((knownCount&bit) && changeCount[id]!=count)reportedElsewhere|=bit;
        knownCount|=bit;changeCount[id]=count;
    }
    int primaryQbss=-1;
    uint8_t survivor=0xff,quiet=0xff,queues=0,baids=0;
    bool csa=false,traffic=false,secondaryIdle=false,survey=false,select=false,changing=false,fwLeave=false,lost=false;

    // iwl_mld_emlsr_check_tpt compares each direction independently. Check
    // secondary usage only after an entire window in the two-link state.
    void count(bool transmit,bool second,unsigned n,uint64_t now) {
        if(!window)window=now;
        if(now-window>=5000)sample(now);
        (transmit?tx:rx)[second]+=n;
        if(!traffic && (tx[0]+tx[1]>=400 || rx[0]+rx[1]>=400)){traffic=true;nextScan=0;}
    }
    void sample(uint64_t now) {
        if(!window || now-window<5000)return;
        const unsigned received=rx[0]+rx[1],sent=tx[0]+tx[1];
        const bool recent=now-window<10000;
        traffic=recent && (received>=400 || sent>=400);
        secondaryIdle=recent && entered && window>=entered && ((received>400 && 100ULL*rx[1]<10ULL*received) ||
                                                      (sent>3000 && 100ULL*tx[1]<10ULL*sent));
        for(unsigned i=0;i<2;++i){windowRx[i]=rx[i];windowTx[i]=tx[i];rx[i]=tx[i]=0;}
        window=now;
    }
    void prevent(uint32_t reason,uint64_t now) {
        if(lastExit!=reason || now-lastExitMs>400000)repeats=0;
        ++repeats;lastExit=reason;lastExitMs=now;entered=0;secondaryIdle=false;
        const bool repeated=reason==FirmwareLeave || reason==Usage || reason==MissedBeacon;
        retry=reason==Throughput?now:now+(repeated && repeats>=2?(repeats==2?300000:600000):30000);
        nextScan=retry;
    }
    // c107 STATISTICS_OPER_NOTIF v4 has four 28-byte link records. PHY 0
    // starts the two 104-byte PHY records. Linux halves each EWMA term.
    void statistics(Bytes bytes,unsigned phy,unsigned width=80) {
        const unsigned offset=4+4*28+phy*104+8;
        if(bytes.size<offset+4)return;
        ownLoad=u32(bytes.data+offset-4);if(ownLoad>100)ownLoad=0;
        const auto load=u32(bytes.data+offset);
        if(load>100)return;
        const auto old=externalLoad;
        externalLoad=(old>>1)+(load>>1);
        const unsigned thresholds[]={width>=160?5U:width==80?7U:10U,25,40,50};
        for(auto threshold:thresholds)if(old<=threshold && externalLoad>threshold)nextScan=0;
    }
    static int beaconLoad(Bytes ies) {
        const auto *qbss=ProfileElements::find(ies,11);
        return qbss && qbss[1]==5?qbss[4]:-1;
    }
    static unsigned channelLoad(ht::Band band,int beacon,unsigned own) {
        if(beacon<0)return band==ht::Band::Ghz24?76U:band==ht::Band::Ghz5?38U:0U;
        const unsigned total=static_cast<unsigned>(beacon),local=own*256/100;
        return local<=total?total-local:total;
    }
    // link.c:1028-1227 estimates 6 GHz data RSSI from the duplicate beacon
    // indication or the difference between primary and operating power limits.
    static int signalAdjustment(const ht::Link &link) {
        const auto &c=link.chandef;
        if(c.band!=ht::Band::Ghz6)return 0;
        const auto control=link.bss.heOp.sixGhz.control;
        const int width=c.phyWidth();
        if((control&4) && width)return static_cast<int>(3*width);
        const auto tpe=ht::rearrange(link.bss.tpe,ht::sixApChandef(c.control,link.bss,c.eht),c);
        const int sub=(static_cast<int>(c.control)-static_cast<int>(c.center)+static_cast<int>(c.width)/10-2)/4;
        auto db=[](const auto &set,int i){return set.valid && i>=0 && i<set.count?set.power[i]/2:127;};
        auto average=[&](const auto &set){
            int sum=0,count=0;
            if(set.valid)for(unsigned i=0;i<set.count && i<c.width/20U;++i)
                if(set.power[i]!=-128){sum+=set.power[i];++count;}
            return count?sum/count/2:127;
        };
        auto lower=[](int a,int b){return a<b?a:b;};
        const int cap=((control>>3)&15)==2?14:23;
        const int base=lower(cap,lower(lower(db(tpe.local[0],0),db(tpe.client[0],0)),
                                       lower(db(tpe.psdLocal[0],sub),db(tpe.psdClient[0],sub))));
        const int wide=lower(cap,lower(lower(db(tpe.local[0],width),db(tpe.client[0],width)),
            lower(average(tpe.psdLocal[0]),average(tpe.psdClient[0]))+3*static_cast<int>(width)));
        return wide>base?wide-base:4;
    }
    static unsigned grade(const ht::Link &link,unsigned energy,Bytes ies,unsigned ownLoad=0) {
        const auto &c=link.chandef;
        // iwl_mld_get_link_grade tables. Each row is an inclusive RSSI
        // boundary for the low/high bands and the resulting throughput grade.
        struct Row {int8_t low,high;uint16_t value;};
        static constexpr Row narrow[]={
            {-94,-95,9},{-92,-93,17},{-90,-90,34},{-87,-87,52},{-83,-84,69},
            {-79,-80,103},{-75,-75,137},{-72,-73,155},{-70,-71,172},{-67,-68,206},
            {-64,-65,230},{-59,-60,258},{-57,-58,287},{-52,-53,310},{-50,-50,345}};
        static constexpr Row forty[]={
            {-95,-95,9},{-93,-93,17},{-91,-92,18},{-89,-90,34},{-87,-87,68},
            {-84,-84,104},{-80,-81,138},{-77,-77,206},{-72,-72,274},{-69,-70,310},
            {-67,-68,344},{-64,-65,412},{-61,-62,460},{-56,-57,516},{-54,-55,574},
            {-49,-50,620},{-46,-47,690}};
        struct Wide {int8_t rssi;uint16_t value;};
        static constexpr Wide eighty[]={{-95,9},{-93,17},{-92,18},{-90,34},{-89,36},
            {-87,68},{-83,136},{-80,208},{-77,276},{-74,412},{-69,548},{-67,620},
            {-66,688},{-61,824},{-59,920},{-54,1032},{-52,1148},{-47,1240},{-44,1380}};
        static constexpr Wide oneSixty[]={{-95,9},{-93,17},{-92,18},{-90,34},{-89,36},
            {-87,68},{-86,72},{-84,136},{-81,272},{-78,416},{-75,552},{-71,824},
            {-67,1096},{-65,1240},{-63,1376},{-59,1648},{-57,1840},{-52,2064},
            {-50,2296},{-46,2480},{-42,2760}};
        static constexpr Wide threeTwenty[]={{-95,9},{-93,17},{-92,18},{-90,34},{-89,36},
            {-87,68},{-86,72},{-84,136},{-83,144},{-81,272},{-78,544},{-75,832},
            {-72,1104},{-69,1648},{-64,2192},{-62,2480},{-61,2752},{-57,3296},
            {-55,3680},{-50,4128},{-47,4592},{-43,4960},{-40,5520}};
        const int signal=energy?-static_cast<int>(energy)+signalAdjustment(link):-127;
        unsigned value=0;
        if(c.width<=40) {
            const Row *rows=c.width==40?forty:narrow;
            const unsigned count=c.width==40?sizeof(forty)/sizeof(Row):sizeof(narrow)/sizeof(Row);
            for(unsigned i=0;i<count;++i){value=rows[i].value;if(signal<=(c.band==ht::Band::Ghz24?rows[i].low:rows[i].high))break;}
        } else {
            const Wide *rows=c.width==80?eighty:c.width==160?oneSixty:threeTwenty;
            const unsigned count=(c.width==80?sizeof(eighty):c.width==160?sizeof(oneSixty):sizeof(threeTwenty))/sizeof(Wide);
            for(unsigned i=0;i<count;++i){value=rows[i].value;if(signal<=rows[i].rssi)break;}
        }
        const unsigned load=channelLoad(c.band,beaconLoad(ies),ownLoad);
        value=value*(256-load)/256;
        return value*(unsigned(c.width)/20-static_cast<unsigned>(__builtin_popcount(c.punctured)))/(c.width/20);
    }
    static unsigned signalLimit(unsigned width) {
        return width==160?58:width==80?61:width==40?64:67;
    }
    uint32_t pair(const ht::Chandef &a,const ht::Chandef &b,unsigned energyA,unsigned energyB,
                  bool bt,bool switching) const {
        uint32_t mask=0;
        if(!energyA || !energyB || energyA>signalLimit(a.width) || energyB>signalLimit(b.width))mask|=Signal;
        if(bt && (a.band==ht::Band::Ghz24 || b.band==ht::Band::Ghz24))mask|=Bluetooth;
        if(switching)mask|=ChannelSwitch;
        if(a.band==b.band) {
            const auto &low=a.center<b.center?a:b;
            const auto &high=a.center<b.center?b:a;
            if(a.band!=ht::Band::Ghz5 || 5000+5*low.center+low.width/2>5330 ||
               5000+5*high.center-high.width/2<5490)mask|=SameBand;
        }
        const unsigned minLoad=a.width>=160?5:a.width==80?7:10;
        const unsigned ratio=a.width/b.width;
        if(externalLoad<minLoad || (ratio==2 && externalLoad<=25) ||
           (ratio==4 && externalLoad<=40) || (ratio>=8 && externalLoad<=50))mask|=Load;
        return mask;
    }
};
}
