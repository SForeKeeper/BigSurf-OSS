// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantRoam.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static uint8_t frame[RoamCandidates::Capacity+64];
// Beacon (0x80) or probe response (0x50) from bssid: SSID, rates, then padding elements.
static Bytes beacon(const uint8_t *bssid,const char *ssid,size_t padding=0,uint8_t subtype=0x80) {
    std::memset(frame,0,sizeof(frame));frame[0]=subtype;std::memset(frame+4,255,6);
    std::memcpy(frame+10,bssid,6);std::memcpy(frame+16,bssid,6);
    size_t pos=36;const size_t n=std::strlen(ssid);frame[pos++]=0;frame[pos++]=static_cast<uint8_t>(n);
    std::memcpy(frame+pos,ssid,n);pos+=n;frame[pos++]=1;frame[pos++]=1;frame[pos++]=0x8c;
    while(padding) {
        const size_t chunk=padding>257?255:padding-2;frame[pos++]=221;frame[pos++]=static_cast<uint8_t>(chunk);pos+=chunk;padding-=chunk+2;
    }
    return {frame,pos};
}
int main() {
    // Feed the production cache the two APs a connected scan heard. The
    // allocator substitutes for IOMalloc and IOFree on the controller gate.
    RoamCandidates cache(std::malloc,[](void *p,size_t){std::free(p);});
    const uint8_t a[]={2,0,0,0,0,1},b[]={2,0,0,0,0,2};
    uint64_t now=500;
    auto observe=[&](Bytes packet,unsigned frequency,uint8_t channel,bool onChannel=true){
        return cache.observe(packet,frequency,channel,onChannel?40:80,7,now,onChannel,true);
    };
    auto select=[&](const uint8_t *peer,unsigned frequency,const char *name) {
        return cache.select(peer,frequency,reinterpret_cast<const uint8_t *>(name),std::strlen(name),now);
    };
    cache.beginScan();
    check(observe(beacon(a,"home"),2437,6) && !select(a,2432,"home"),"one canonical channel");
    auto *entry=observe(beacon(a,"home"),2437,6,false);
    check(entry && entry->energy==40,"adjacent-channel duplicate preserves on-channel signal");
    check(observe(beacon(b,"other",0,0x50),5180,36),"named probe response admitted");
    cache.beginScan();now+=20000;
    check(observe(beacon(b,""),5180,36) && select(b,5180,"other")->frame[0]==0x50,
          "hidden beacon refreshes the named target across scans");
    now+=20000;
    check(select(b,5180,"other") && !select(a,2437,"home"),"30 second lifetime runs from most recent reception");
    check(observe(beacon(b,"renamed"),5180,36) && select(b,5180,"renamed") && !select(b,5180,"other"),
          "visible rename supersedes the previous probe");
    auto probeMove=beacon(a,"home",0,0x50);
    const uint8_t ecsa[]={60,4,1,81,6,2};std::memcpy(frame+probeMove.size,ecsa,sizeof(ecsa));probeMove.size+=sizeof(ecsa);
    check(observe(probeMove,2437,6) && !select(a,2437,"home"),"fresh ECSA quiet mode blocks authentication");
    put32(frame+24,1000001);
    check(observe(probeMove,2437,6) && select(a,2437,"home"),"stuck same-channel ECSA in probe responses");
    auto broken=beacon(b,"home");frame[37]=9;check(!observe(broken,5180,36),"malformed SSID element ignored");
    broken=beacon(b,"home");frame[broken.size-2]=200;check(!observe(broken,5180,36),"truncated element ignored");
    broken=beacon(b,"home");frame[0]=0x40;check(!observe(broken,5180,36),"probe request ignored");
    broken=beacon(b,"home");frame[16]|=1;check(!observe(broken,5180,36),"group BSSID ignored");
    check(!observe(beacon(b,"home",RoamCandidates::Capacity),5180,36),"oversized frame ignored");
    const auto large=beacon(b,"home",RoamCandidates::Capacity-45);
    check(large.size==RoamCandidates::Capacity && observe(large,5180,36) &&
          select(b,5180,"home")->length==large.size,"full-sized observation retained");
    cache.beginScan();
    for(unsigned i=0;i<RoamCandidates::Slots;++i) {
        uint8_t c[]={2,1,0,0,0,static_cast<uint8_t>(i)};
        check(observe(beacon(c,"guest"),2412,1),"slot filled");
    }
    check(!select(a,2437,"home") && !select(b,5180,"home"),"older scans make room for current results");
    check(!observe(beacon(a,"home"),5180,36),"full scan retains previously reported BSSes");
    uint8_t first[]={2,1,0,0,0,0};check(select(first,2412,"guest"),"first candidate survives crowded scan");
    cache.reset();check(!select(first,2412,"guest"),"new owner forgets candidates");
    // mac80211 ewma_beacon_signal (precision 4, weight 1/16), 4 beacons before it counts.
    LinkSignal signal;check(!signal.average() && !signal.count(),"no beacon, no signal");
    signal.beacon(-50);signal.beacon(-50);signal.beacon(-50);check(!signal.average() && signal.count()==3,"three beacons are not yet an average");
    signal.beacon(-50);check(signal.average()==-50,"steady beacons average to their signal");
    unsigned long internal=50UL<<4;
    for(int i=0;i<20;++i){signal.beacon(-80);internal=(((internal<<4)-internal)+(80UL<<4))>>4;}
    check(signal.average()==-static_cast<int32_t>(internal>>4) && signal.average()<-70 && signal.average()>-80,"drop follows Linux ewma arithmetic");
    signal.beacon(0);signal.beacon(5);signal.beacon(-128);check(signal.count()==24,"invalid readings ignored");
    signal.reset();check(!signal.average() && !signal.count(),"reset on a new association");
    std::printf("PASS SupplicantRoamTests checks=%u\n",checks);
}
