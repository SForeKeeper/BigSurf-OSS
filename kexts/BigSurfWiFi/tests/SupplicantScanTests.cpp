// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantScan.hpp"
#include "MccPolicy.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool v,const char *why){++checks;if(!v){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
int main() {
    BSSupplicantScan r={};r.lease={1,sizeof(r.lease),7};wire::ScanRequest out;
    const uint8_t mac[]={2,3,4,5,6,7};const SupplicantScan::Channel channels[]={{1,false},{14,true},{36,false},{52,true},{181,false}};
    auto build=[&](){return SupplicantScan::build(r,channels,5,mac,3,out);};
    check(SupplicantScan::valid(r) && build(),"passive full-band request accepted");
    // #700: an unbound boot scan with no desired SSID selects no BSS.
    check(SupplicantScan::completion(false,0)==SupplicantScan::Completion::Idle,"unbound scan without SSID joins nothing");
    check(SupplicantScan::completion(false,4)==SupplicantScan::Completion::Select,"explicit connect still selects its SSID");
    check(SupplicantScan::completion(true,0)==SupplicantScan::Completion::Report &&
          SupplicantScan::completion(true,4)==SupplicantScan::Completion::Report,"bound scan always goes to the supplicant");
    check(out.count==5 && out.general.flags==(2|128|(1U<<11)) && out.uid==3 && out.scheduleIterations==1,"explicit passive command and bounded schedule");
    // Linux mld/scan.c iwl_mld_scan_cmd_set_dwell / set_chan_params defaults.
    check(out.general.default2G==2 && out.general.default5G==8 && out.general.social==10 && out.general.budget==300 &&
          out.general.activeDwell[0]==10 && out.general.activeDwell[1]==10 && out.general.passiveDwell[0]==110 &&
          out.general.passiveDwell[1]==110 && out.general.priority==6 && out.priority==6,"adaptive dwell parameters match Linux");
    check(!out.general.maxOut[0] && !out.general.suspend[0] && !out.general.maxOut[1] && !out.general.suspend[1] &&
          !out.general.flags2 && !out.general.fragments[0],"unassociated scan has no out-of-channel limit");
    check(out.channelFlags==(1U<<5) && out.aps[0]==10 && out.aps[1]==2,"channel order enabled and Linux n_aps override pair");
    for(unsigned i=0;i<out.count;++i)check(!(out.channels[i].flags&(3U<<20)) && out.channels[i].iterations==1 && !out.channels[i].interval,"no per-channel n_aps override");
    using Type=SupplicantScan::Type;using Level=TrafficLoad::Level;
    // iwl_mld_get_scan_type and scan_timing[] (mld/scan.c): the timing and
    // fragment fields each load level puts in the firmware command.
    check(SupplicantScan::type(false,Level::High)==Type::Unassociated && SupplicantScan::type(true,Level::Low)==Type::Wild &&
          SupplicantScan::type(true,Level::Medium)==Type::Mild && SupplicantScan::type(true,Level::High)==Type::Fragmented,
          "scan type follows association and traffic load");
    check(SupplicantScan::build(r,channels,5,mac,3,out,Type::Wild) && out.general.maxOut[0]==120 && out.general.suspend[0]==30 &&
          !out.general.maxOut[1] && !out.general.suspend[1] && !out.general.fragments[0] && !(out.general.flags&(1U<<3)) &&
          out.channelFlags==(1U<<5),"associated scan on an idle link uses Linux WILD timing");
    check(SupplicantScan::build(r,channels,5,mac,3,out,Type::Mild) && out.general.maxOut[0]==120 && out.general.suspend[0]==120 &&
          !out.general.fragments[0] && !(out.general.flags&(1U<<3)) && out.channelFlags==(1U<<5),
          "medium load: MILD returns to the channel for as long as it leaves");
    check(SupplicantScan::build(r,channels,5,mac,3,out,Type::Fragmented) && out.general.maxOut[0]==44 && out.general.suspend[0]==95 &&
          out.general.fragments[0]==3 && !out.general.fragments[1] && (out.general.flags&(1U<<3)) && !(out.general.flags&(1U<<4)) &&
          !out.general.maxOut[1] && !out.general.suspend[1] && out.channelFlags==((1U<<5)|(1U<<3)),
          "high load: FRAGMENTED on the low-band LMAC with three fragments and EBS_FRAG");
    check(SupplicantScan::watchdogTicks(Type::Wild)==150 && SupplicantScan::watchdogTicks(Type::Unassociated)==150 &&
          SupplicantScan::watchdogTicks(Type::Mild)>=2*120 && SupplicantScan::watchdogTicks(Type::Fragmented)>=2*210,
          "the scan watchdog leaves twice the longest passive scan of each type");
    {
        // mld/stats.c iwl_mld_stats_recalc_traffic_load on STATISTICS_OPER_NOTIF.
        auto notif=[](uint32_t stamp,uint32_t airTime,unsigned link=0) {
            std::vector<uint8_t> b(4+28*4+64,0);put32(b.data(),stamp);put32(b.data()+4+28*link+4,airTime);return b;
        };
        auto feed=[&](TrafficLoad &t,uint32_t stamp,uint32_t airTime){const auto b=notif(stamp,airTime);return t.update({b.data(),b.size()},0);};
        TrafficLoad t;
        check(feed(t,1000000,4000000) && t.level()==Level::Low && !t.percent() && t.updates()==1,"the first notification only sets the reference time");
        check(feed(t,6000000,400000) && t.percent()==8 && t.level()==Level::Low,"8% air time is low load");
        check(feed(t,11000000,500000) && t.percent()==10 && t.level()==Level::Low,"exactly 10% stays low");
        check(feed(t,16000000,550000) && t.percent()==11 && t.level()==Level::Medium,"above 10% is medium load");
        check(feed(t,21000000,2500000) && t.percent()==50 && t.level()==Level::Medium,"exactly 50% stays medium");
        check(feed(t,26000000,2600000) && t.percent()==52 && t.level()==Level::High,"above 50% is high load");
        check(feed(t,26400000,400000) && !t.percent() && t.level()==Level::Low,"a window under 500 ms counts as no load");
        t.reset();check(feed(t,0xfffffff0U,0) && feed(t,5000000U-0x10U,2500000) && t.percent()==50,"the window survives a wrap of the firmware clock");
        const auto other=notif(31000000,5000000,1);TrafficLoad link0;feed(link0,26000000,0);
        check(link0.update({other.data(),other.size()},0) && link0.level()==Level::Low,"another link's air time is not counted");
        const auto full=notif(1,1);
        check(!t.update({full.data(),4+27},0) && !t.update({nullptr,200},0) && !t.update({full.data(),full.size()},4),"short payload and invalid link refused");
        t.reset();check(t.level()==Level::Low && !t.updates() && !t.percent(),"reset returns to low load");
        const auto clear=TrafficLoad::clear(),on=TrafficLoad::periodic(true),off=TrafficLoad::periodic(false);
        check(u32(clear.bytes)==2 && !u32(clear.bytes+4) && u32(clear.bytes+8)==3,"clear: on demand, both operational types");
        check(!u32(on.bytes) && u32(on.bytes+4)==5 && u32(on.bytes+8)==3,"periodic: every 5 s, both operational types");
        check(u32(off.bytes)==1 && !u32(off.bytes+4) && !u32(off.bytes+8),"disable: notifications off");
        check(TrafficLoad::versionSupported(3) && TrafficLoad::versionSupported(4) && !TrafficLoad::versionSupported(2) && !TrafficLoad::versionSupported(5),
              "notification versions 3 and 4 only");
    }
    // The owner reports a scan aborted for any nonzero SCAN_DONE flags, and
    // wpa_supplicant's bgscan re-arms its timer only from a scan that was not
    // aborted: dropped scan frames must not stop the periodic scans.
    check(!SupplicantScan::doneFlags(false),"a scan the firmware completed carries no flag, whatever the event ring dropped");
    check(SupplicantScan::doneFlags(true)==BS_SUPPLICANT_SCAN_DONE_ABORTED,"only a firmware abort marks SCAN_DONE aborted");
    {
        // Connected-scan cadence: the gap runs from one scan's end to the next start.
        ScanCadence c;
        check(!c.finish(50),"no connected scan running");
        c.start(1000);check(c.count==1 && c.running && !c.gap,"first scan has no gap");
        check(c.finish(5200) && c.duration==4200 && c.durationMax==4200,"duration of the first scan");
        c.start(305200);check(c.count==2 && c.gap==300000 && c.gapMin==300000 && c.gapMax==300000,"gap after a 300 s interval");
        check(c.finish(308200) && c.duration==3000 && c.durationMax==4200,"largest duration kept");
        c.start(338200);c.finish(340000);
        check(c.count==3 && c.gap==30000 && c.gapMin==30000 && c.gapMax==300000 && !c.finish(340001),"smallest and largest gap kept; one finish per scan");
    }
    check(build(),"rebuild unassociated");
    for(unsigned i=0;i<out.count;++i)check(out.channels[i].flags==scanChannelBandFlag(channels[i].number),"passive scan has no probe bitmap");
    check(out.header.length==26 && out.probe[0]==0x40 && out.probe[24]==0 && out.probe[25]==0 &&
          !std::memcmp(out.probe+10,mac,6) && out.bands[0].offset==26 && out.bands[0].length==19 && out.bands[1].offset==45 &&
          out.bands[1].length==10 && out.common.offset==55,"probe template has wildcard IE and band rates");
    {const uint8_t low[]={1,8,0x82,0x84,0x8b,0x96,12,18,24,36,50,4,48,72,96,108,3,1,0};
     check(!std::memcmp(out.probe+26,low,sizeof(low)),"2.4 GHz rates split with extended rates and DS placeholder");}
    r.ssidCount=1;check(build() && out.general.flags==(2|128) && out.ssids[0].length==0 && out.general.budget==300,"active wildcard differs from passive discovery");
    check(out.channels[0].flags==((1U<<30)|1) && out.channels[2].flags==1 && out.channels[1].flags==(1U<<30) && out.channels[3].flags==0,"NVM/MCC passive restrictions dominate active wildcard");
    r.ssids[0].length=3;std::memcpy(r.ssids[0].data,"lab",3);
    check(build() && out.general.flags==(2|64|128) && out.general.budget==100 && out.ssids[0].length==3 && !std::memcmp(out.ssids[0].data,"lab",3),"single directed SSID uses all RX chains and directed budget");
    r.ssidCount=3;r.ssids[1].length=2;r.ssids[1].data[0]=0;r.ssids[1].data[1]=255;
    check(build() && out.ssids[0].length==0 && out.ssids[1].length==2 && out.ssids[1].data[1]==255 && out.ssids[2].length==3 && out.channels[2].flags==7,"firmware SSID order reversed with exact binary names and wildcard");
    r.frequencyCount=2;r.frequencies[0]=5260;r.frequencies[1]=5180;
    check(build() && out.count==2 && out.channels[0].number==36 && out.channels[0].flags==7 && out.channels[1].number==52 && out.channels[1].flags==0,"selected channels only, without overriding passive restriction");
    r.frequencies[0]=5200;check(!build(),"frequency absent from permitted table rejected");r.frequencies[0]=5260;
    auto bad=r;bad.frequencies[1]=5260;check(!SupplicantScan::valid(bad),"duplicate frequency rejected");
    for(unsigned f:{0U,2413U,5960U,5935U,7135U,UINT32_MAX}){bad=r;bad.frequencies[0]=f;check(!SupplicantScan::valid(bad),"invalid/unsupported frequency rejected");}
    // #672 6 GHz frequencies are valid and left to the split scan's 6 GHz part.
    for(unsigned f:{5955U,6115U,7115U}){bad=r;bad.frequencies[0]=f;check(SupplicantScan::valid(bad),"6 GHz frequency accepted");}
    {auto six=r;six.frequencies[0]=6115;
     check(SupplicantScan::build(six,channels,5,mac,3,out) && out.count==1 && out.channels[0].number==36,"first part keeps the 2.4/5 GHz channels of a mixed request");
     six.frequencyCount=1;six.frequencies[1]=0;
     check(!SupplicantScan::selects(six,channels,5) && !SupplicantScan::build(six,channels,5,mac,3,out),"a 6 GHz-only request has no first part");}
    bad=r;bad.ssids[1]=bad.ssids[0];check(!SupplicantScan::valid(bad),"duplicate SSID rejected");
    bad=r;bad.ssids[0].data[31]=1;check(!SupplicantScan::valid(bad),"SSID padding must be zero");
    bad=r;bad.ssids[3].data[0]=1;check(!SupplicantScan::valid(bad),"unused slots must be zero");
    bad=r;bad.ssids[0].reserved[2]=1;check(!SupplicantScan::valid(bad),"SSID reserved bytes rejected");
    bad=r;bad.reserved[1]=1;check(!SupplicantScan::valid(bad),"reserved words rejected");
    bad=r;bad.ssidCount=17;check(!SupplicantScan::valid(bad),"SSID count bounded");
    bad=r;bad.frequencyCount=65;check(!SupplicantScan::valid(bad),"frequency count bounded");
    bad=r;bad.lease.generation=0;check(!SupplicantScan::valid(bad),"zero epoch refused");
    r={};r.lease={1,sizeof(r.lease),8};r.ssidCount=16;
    for(unsigned i=0;i<16;++i){r.ssids[i].length=32;std::memset(r.ssids[i].data,i+1,32);}
    check(build() && out.channels[2].flags==65535 && out.ssids[0].data[0]==16 && out.ssids[15].data[0]==1,"maximum names/length and bitmap fit firmware fields");
    check(!SupplicantScan::build(r,channels,0,mac,0,out) && !SupplicantScan::build(r,channels,5,mac,4,out),"no channels and invalid scan ID rejected");
    // Scan observations: beacons/probe responses only; a connected scan never
    // fills the slots that rekey EAPOL, protected management and SCAN_DONE need.
    {
        using O=SupplicantScan::Observation;uint8_t frame[36]={0x80};
        check(SupplicantScan::observe(frame,36,false,31)==O::Report && SupplicantScan::observe(frame,36,true,0)==O::Report,"beacon reported");
        frame[0]=0x50;check(SupplicantScan::observe(frame,36,true,23)==O::Report,"probe response reported below the reserve");
        check(SupplicantScan::observe(frame,36,true,24)==O::Drop && SupplicantScan::observe(frame,36,true,32)==O::Drop,"connected scan keeps eight slots free");
        check(SupplicantScan::observe(frame,36,false,24)==O::Report,"discovery scan unchanged by the reserve");
        for(uint8_t kind:{uint8_t(0x40),uint8_t(0xb0),uint8_t(0xd0),uint8_t(0x88),uint8_t(0x84),uint8_t(0xc0)}) {
            frame[0]=kind;check(SupplicantScan::observe(frame,36,true,0)==O::Ignore,"other frames are not scan results");
        }
        frame[0]=0x80;check(SupplicantScan::observe(frame,23,true,0)==O::Ignore && SupplicantScan::observe(nullptr,36,true,0)==O::Ignore,"short frame ignored");
    }
    // #540: production MCC policy -> the production scan builder. Bit 4 is
    // RADAR, including the realizable ACTIVE|RADAR combination; VALID alone
    // is passive, and ACTIVE without VALID must never enable a channel.
    struct Flags {uint8_t bits;bool valid,active;};
    const Flags policies[]={{0,false,false},{8,false,true},{1,true,false},
                            {9,true,true},{17,true,false},{25,true,false}};
    for(const auto &nvm:policies)for(const auto &mcc:policies) {
        const MccChannel base[]={{36,9},{56,nvm.bits}};
        MccResponse response;response.channelCount=2;
        response.channelFlags[0]=9;response.channelFlags[1]=mcc.bits;
        MccEffectivePolicy policy;
        check(policy.refresh(base,2,response),"MCC combinations produce a policy");
        const bool enabled=nvm.valid && mcc.valid;
        const bool active=enabled && nvm.active && mcc.active;
        check(policy.band5G[1].enabled==enabled && policy.band5G[1].passive==!active,
              "validity, active permission and radar restrictions intersect");
        SupplicantScan::Channel permitted[2];unsigned count=0;
        for(unsigned i=0;i<policy.count5G;++i)if(policy.band5G[i].enabled)
            permitted[count++]={policy.band5G[i].number,policy.band5G[i].passive};
        for(unsigned ssids=0;ssids<3;++ssids)for(bool connected:{false,true})for(bool filtered:{false,true}) {
            BSSupplicantScan request={};request.lease={1,sizeof(request.lease),9};
            request.ssidCount=ssids?1:0;
            if(ssids==2){request.ssids[0].length=3;std::memcpy(request.ssids[0].data,"lab",3);}
            if(filtered){request.frequencyCount=1;request.frequencies[0]=5280;}
            const bool built=SupplicantScan::build(request,permitted,count,mac,1,out,connected?SupplicantScan::Type::Wild:SupplicantScan::Type::Unassociated);
            check(built==(!filtered || enabled),"filtered scan cannot enable an invalid MCC/NVM channel");
            if(!built)continue;
            check(out.count==(filtered?1:unsigned(1+enabled)),"full and fast frequency scans use only enabled channels");
            check(bool(out.general.flags&(1U<<11))==!ssids,
                  "SSID-less scan forces passive even on active-capable channels");
            check(out.general.maxOut[0]==(connected?120:0) && out.general.passiveDwell[0]==110,
                  "connected/background timing preserves passive dwell policy");
            for(unsigned i=0;i<out.count;++i) {
                const auto &channel=out.channels[i];
                const uint32_t expected=ssids && (channel.number==36 || active)?1:0;
                check(channel.flags==expected,"passive/DFS has zero SSID bitmap in every scan variant");
            }
        }
    }
    std::printf("PASS SupplicantScanTests checks=%u\n",checks);
}
