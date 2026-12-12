// SPDX-License-Identifier: BSD-3-Clause
// #672 6 GHz band, RNR parsing and the 6 GHz scan part (SixGhz.hpp).
#include "SixGhz.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool v,const char *why){++checks;if(!v){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
static void put(std::vector<uint8_t> &v,std::initializer_list<uint8_t> b){v.insert(v.end(),b);}
static void put32le(std::vector<uint8_t> &v,uint32_t x){for(unsigned i=0;i<4;++i)v.push_back(static_cast<uint8_t>(x>>(8*i)));}
static const uint8_t home[]={'h','o','m','e'};
// Beacon elements: SSID "home", then one RNR element of the given records.
static std::vector<uint8_t> beacon(const std::vector<uint8_t> &rnr) {
    std::vector<uint8_t> v;put(v,{0,4,'h','o','m','e',1,1,0x8c});
    v.push_back(201);v.push_back(static_cast<uint8_t>(rnr.size()));v.insert(v.end(),rnr.begin(),rnr.end());return v;
}
// One Neighbor AP Information field with one TBTT information field.
static void neighbor(std::vector<uint8_t> &v,uint8_t opClass,uint8_t channel,uint8_t length,const uint8_t bssid[6],
                     uint8_t params,uint32_t shortSsid=0,int8_t psd=six::PsdReserved,uint16_t mld=0) {
    put(v,{0x00,length,opClass,channel});
    const auto start=v.size();if(length<8){v.insert(v.end(),length,0);return;}
    v.push_back(0xff);v.insert(v.end(),bssid,bssid+6);
    if(length>9){put32le(v,shortSsid);v.push_back(params);if(length>=13)v.push_back(static_cast<uint8_t>(psd));
        if(length>=16){v.push_back(0);v.push_back(static_cast<uint8_t>(mld));v.push_back(static_cast<uint8_t>(mld>>8));}}
    else{v.push_back(params);if(length==9)v.push_back(static_cast<uint8_t>(psd));}
    while(v.size()-start<length)v.push_back(0);
}
static six::Band openBand(bool he=true) {
    uint32_t flags[110]={};for(unsigned i=51;i<110;++i)flags[i]=9;six::Band b;b.mcc(flags,110,flags,110,he?ht::Sku11ax:0);return b;
}
// #673 node channel and frame helpers. A channel with net80211's two fields.
struct Chan {uint16_t ic_flags=0,ic_freq=0;};
constexpr uint16_t Ofdm5=0x140,Passive=0x200;
static std::vector<uint8_t> frame(uint8_t type,const uint8_t bssid[6],const std::vector<uint8_t> &ies) {
    std::vector<uint8_t> v(36,0);v[0]=type;for(unsigned i=0;i<6;++i){v[10+i]=bssid[i];v[16+i]=bssid[i];}
    for(unsigned i=0;i<8;++i)v[24+i]=static_cast<uint8_t>(i+1);v[32]=100;v[34]=0x11;v[35]=0x01;
    v.insert(v.end(),ies.begin(),ies.end());return v;
}
static void nodeHelpers() {
    // Channel table: open, passive and closed entries; the pointer's table is the band.
    uint32_t nvm[110]={},map[110]={};for(unsigned i=51;i<110;++i){nvm[i]=0xe09;map[i]=0xe09;}
    map[51+9]=0x201;map[51+10]=0; // 37 passive (no ACTIVE), 41 closed by the map
    six::Band b;b.mcc(nvm,110,map,110,ht::Sku11ax);Chan table[six::Count];
    six::channelTable(b,table,Ofdm5,Passive);
    check(table[0].ic_flags==Ofdm5 && table[0].ic_freq==5955 && table[9].ic_flags==(Ofdm5|Passive) && !table[10].ic_flags &&
          table[10].ic_freq==6155 && table[58].ic_freq==7115,"6 GHz channel table: flags follow the band, frequencies always set");
    Chan other[256];
    check(six::numberOf(table,&table[0])==1 && six::numberOf(table,&table[9])==37 && six::numberOf(table,&table[58])==233 &&
          !six::numberOf(table,&other[37]) && !six::numberOf(table,static_cast<const Chan *>(nullptr)),"6 GHz number from the channel pointer");
    six::Band closed;closed.mcc(nvm,110,map,51,ht::Sku11ax);six::channelTable(closed,table,Ofdm5,Passive);
    bool none=true;for(const auto &c:table)none=none && !c.ic_flags;check(none,"a non-UHB map closes every table entry");
    six::Band noHe;noHe.mcc(nvm,110,map,110,0);six::channelTable(noHe,table,Ofdm5,Passive);
    none=true;for(const auto &c:table)none=none && !c.ic_flags;check(none,"no 11ax SKU: no 6 GHz channel");
    // Permissions from the map's width bits and the capability.
    static ht::Permission p[234];
    six::permissions(b,map,110,ht::RegulatoryAllow80|ht::RegulatoryAllow160|ht::RegulatoryAllow320,p);
    check(p[1].enabled && p[1].eighty && p[1].oneSixty && p[1].threeTwenty && p[37].enabled && !p[37].eighty && !p[41].enabled &&
          !p[2].enabled && p[1].noVlpClient && p[1].noAfcClient,"6 GHz permissions from the map");
    six::permissions(b,map,110,ht::RegulatoryAllow80,p);
    check(p[1].eighty && !p[1].oneSixty && !p[1].threeTwenty,"capability without 160/320");
    map[51]|=1U<<13;six::Band vlp;vlp.mcc(nvm,110,map,110,ht::Sku11ax);six::permissions(vlp,map,110,0,p);
    check(p[1].enabled && !p[1].noVlpClient && !p[1].eighty,"VLP client permission carried, no 80 without the capability");
    six::permissions(b,nullptr,0,ht::RegulatoryAllow80,p);check(p[1].enabled && !p[1].eighty,"no flags: 20 MHz only");
    // Beacon: fixed fields, SSID, rates merged up to 15, DTIM period, elements.
    const uint8_t ap[6]={0x02,0xaa,0xbb,0xcc,0xdd,0xee};
    std::vector<uint8_t> ies;put(ies,{0,4,'h','o','m','e',1,8,0x8c,0x12,0x98,0x24,0xb0,0x48,0x60,0x6c,5,4,0,3,0,0,50,8,1,2,3,4,5,6,7,8});
    six::Beacon beacon;auto f=frame(0x80,ap,ies);
    check(beacon.parse({f.data(),f.size()}) && !std::memcmp(beacon.bssid,ap,6) && beacon.interval==100 && beacon.capabilities==0x0111 &&
          beacon.tstamp[0]==1 && beacon.tstamp[7]==8 && beacon.ssidLength==4 && !std::memcmp(beacon.ssid,"home",4) &&
          beacon.rateCount==15 && beacon.rates[0]==0x8c && beacon.rates[8]==1 && beacon.rates[14]==7 && beacon.dtimPeriod==3 &&
          beacon.elements.data==f.data()+36 && beacon.elements.size==ies.size(),"beacon fields as recv_probe_resp reads them");
    f[0]=0x50;check(beacon.parse({f.data(),f.size()}),"probe response");
    f[0]=0x40;check(!beacon.parse({f.data(),f.size()}),"probe request rejected");
    f[0]=0x80;f[16]|=1;check(!beacon.parse({f.data(),f.size()}),"group BSSID rejected");
    std::vector<uint8_t> bad(ies);bad.back()=0;bad.push_back(5);bad.push_back(9);f=frame(0x80,ap,bad);
    check(!beacon.parse({f.data(),f.size()}),"truncated element rejected");
    std::vector<uint8_t> noRates={0,4,'h','o','m','e'};f=frame(0x80,ap,noRates);check(!beacon.parse({f.data(),f.size()}),"no rates rejected");
    std::vector<uint8_t> longSsid={0,33};longSsid.insert(longSsid.end(),33,'x');put(longSsid,{1,1,0x8c});f=frame(0x80,ap,longSsid);
    check(!beacon.parse({f.data(),f.size()}),"33-byte SSID rejected");

}
// #673 TPE parsing and rearrangement, power type and AP_TX_POWER_CONSTRAINTS.
static std::vector<uint8_t> sixBss(uint8_t control,const std::vector<uint8_t> &tpe) {
    std::vector<uint8_t> v={255,22,35, 0x01,0x00,0x80,0x10,0x00,0x00, 0x04,0x20,0x08,0,0,0,0,0,0,0x80,0, 0xfa,0xff,0xfa,0xff,
        255,12,36, 0xf4,0x3f,0x02,0x15,0xfc,0xff, 37,control,39,0,6, 255,3,59,0xbd,0x36,
        221,24,0,0x50,0xf2,2,1,1,0x81,0,0x03,0xa4,0,0,0x27,0xa4,0,0,0x42,0x43,0x5e,0,0x62,0x32,0x2f,0};
    v.insert(v.end(),tpe.begin(),tpe.end());return v;
}
static void transmitPower() {
    ht::Tpe t;
    const uint8_t eirp5[]={0x03,1,2,3,4,5};t.element(eirp5,6);
    check(t.local[0].valid && t.local[0].count==5 && t.local[0].power[4]==5 && !t.client[0].valid,"local EIRP with the 320 MHz entry");
    const uint8_t eirp3[]={0x03,1,2,3,4};ht::Tpe u;u.element(eirp3,5);check(u.local[0].count==4 && u.local[0].power[4]==127,"no fifth entry");
    const uint8_t badCategory[]={0x80,1},badCount[]={0x04,1,2,3,4,5},shortEirp[]={0x12,1,2};
    ht::Tpe w;w.element(badCategory,2);w.element(badCount,6);w.element(shortEirp,3);
    check(!w.local[0].valid && !w.local[1].valid && !w.client[0].valid,"invalid TPE elements ignored");
    const uint8_t psdAll[]={0x08,20};w.element(psdAll,2);
    bool all=true;for(auto x:w.psdLocal[0].power)all=all && x==20;
    check(w.psdLocal[0].valid && w.psdLocal[0].count==16 && !w.psdLocal[0].n && all,"PSD count 0: one value for every subchannel");
    const uint8_t psdExt[]={0x5b,1,2,3,4,2,5,6},psdShort[]={0x1b,1,2,3,4,3,5};
    w.element(psdExt,8);w.element(psdShort,7);
    check(w.psdClient[1].valid && w.psdClient[1].count==6 && w.psdClient[1].n==4 && w.psdClient[1].power[5]==6 &&
          w.psdClient[1].power[6]==127 && w.psdLocal[0].count==16,"PSD N and K values (subordinate), truncated extension ignored");
    const uint8_t later[]={0x03,9,9,9,9};w.element(later,5);check(w.local[0].count==4 && w.local[0].power[0]==9,"a later element replaces");
    // mlme.c's example: a 320 MHz EHT AP whose HE channel is the 80 MHz at
    // subchannels 8-11, used at 160 MHz: power idx 0-3 and 12-15.
    ht::Tpe e;uint8_t psd[18]={0x0b,100,101,102,103,12};for(unsigned i=0;i<12;++i)psd[6+i]=static_cast<uint8_t>(104+i);e.element(psd,18);
    ht::Chandef ap=ht::legacy(33,ht::Band::Ghz6);ap.width=320;ap.center=31;ht::Chandef used=ap;used.width=160;used.center=47;
    check(ht::subchannelOffset(ap,4)==8 && ht::subchannelOffset(ap,8)==8 && !ht::subchannelOffset(ap,16),"subchannel offsets");
    const auto r=ht::rearrange(e,ap,used);
    const int8_t want[16]={100,101,102,103,112,113,114,115,127,127,127,127,127,127,127,127};
    check(!std::memcmp(r.psdLocal[0].power,want,16) && r.psdLocal[0].count==8,"PSD put in the used channel's order");
    const auto r80=ht::rearrange(u,ap,ht::primary(ap,80));check(r80.local[0].count==3 && r80.local[0].power[3]==4,"EIRP count limited, values kept");
    // Power type and the command on a selected 6 GHz link.
    const auto o=ht::own(3,3,0x1f);static ht::Permission six[234];
    for(unsigned n=1;n<=233;n+=4){six[n].enabled=six[n].eighty=true;}
    ht::Policy policy;policy.sixGhz=true;policy.six=six;
    const auto band=openBand();
    std::vector<uint8_t> tpe={195,4,0x02,40,38,36, 195,5,0x1b,10,11,12,13};
    static ht::Link link;auto bss=sixBss(0x02,tpe);link.select(o,{bss.data(),bss.size()},37,nullptr,policy);
    wire::TxPowerConstraints cmd;
    check(link.chandef.he && link.chandef.width==80 && six::txPowerConstraints(link,band,cmd) && cmd.apType==0 && !cmd.link &&
          cmd.eirp[0]==40 && cmd.eirp[2]==36 && cmd.eirp[3]==127 && cmd.psd[0]==10 && cmd.psd[3]==13 && cmd.psd[4]==127,
          "LPI AP: the lower of local and client entries");
    bss=sixBss(0x02|(1<<3),{});link.select(o,{bss.data(),bss.size()},37,nullptr,policy);
    check(six::txPowerConstraints(link,band,cmd) && cmd.apType==1 && cmd.eirp[0]==127 && cmd.psd[15]==127,"SP AP, no envelope");
    bss=sixBss(0x02|(2<<3),{});link.select(o,{bss.data(),bss.size()},37,nullptr,policy);
    check(six::txPowerConstraints(link,band,cmd) && cmd.apType==2,"VLP AP");
    bss=sixBss(0x02|(8<<3),{});link.select(o,{bss.data(),bss.size()},37,nullptr,policy);
    check(six::txPowerConstraints(link,band,cmd) && cmd.apType==0,"indoor SP without AFC client: LPI");
    bss=sixBss(0x02|(5<<3),{});link.select(o,{bss.data(),bss.size()},37,nullptr,policy);
    check(link.chandef.he && !six::txPowerConstraints(link,band,cmd),"unknown regulatory info: no command");
    link.select(o,{bss.data(),bss.size()},36,nullptr,ht::Policy());check(!six::txPowerConstraints(link,band,cmd),"5 GHz link: no command");
}
int main() {
    // CRC-32 check value; the short SSID is ~crc32_le(~0, ...).
    check(six::shortSsid(reinterpret_cast<const uint8_t *>("123456789"),9)==0xcbf43926U,"short SSID is CRC-32");
    check(six::channelOf(5955)==1 && six::channelOf(7115)==233 && !six::channelOf(5935) && !six::channelOf(5960) &&
          six::frequency(37)==6135 && six::psc(5) && six::psc(229) && !six::psc(1) && six::indexOf(233)==58,"6 GHz channel numbering");

    // Band from NVM and MCC (iwl_init_channel_map / regdom flags).
    {
        uint32_t nvm[110]={},mcc[110]={};
        for(unsigned i=51;i<110;++i){nvm[i]=9;mcc[i]=1;}
        mcc[51+9]=9|six::FlagVlp|six::FlagAfc;mcc[51+1]=0;
        six::Band b;b.mcc(nvm,110,mcc,110,ht::Sku11ax);
        check(b.enabledCount()==58 && b.pscCount()==14 && !b.usable(5) && b.usable(37) && b.usable(1),"MCC closes channel 5, opens the rest");
        check(b.channels[9].number==37 && !b.channels[9].passive && !b.channels[9].noVlpClient && !b.channels[9].noAfcClient &&
              b.channels[0].passive && b.channels[0].noVlpClient && b.channels[0].noAfcClient,"active and VLP/AFC client rules follow the map");
        b.mcc(nvm,110,mcc,51,ht::Sku11ax);check(!b.enabledCount(),"a non-UHB map leaves 6 GHz closed");
        b.mcc(nvm,51,mcc,110,ht::Sku11ax);check(!b.enabledCount(),"a non-UHB NVM has no 6 GHz");
        b.mcc(nvm,110,mcc,110,0);check(!b.enabledCount() && !b.usable(37),"no HE without the 11ax SKU bit");
        b.nvm(nvm,110,ht::Sku11ax);check(b.enabledCount()==59 && !b.channels[3].passive,"NVM alone before an MCC map");
    }

    const uint8_t apA[6]={0x02,0x11,0x22,0x33,0x44,0x55},apB[6]={0x02,0x11,0x22,0x33,0x44,0x66},apC[6]={0x02,0x11,0x22,0x33,0x44,0x77};
    // RNR parsing (cfg80211_parse_colocated_ap).
    {
        std::vector<uint8_t> rnr;
        neighbor(rnr,131,33,13,apA,0x40|0x10,0x12345678,20);          // colocated, ESS, short SSID, PSD
        neighbor(rnr,131,37,8,apB,0x40|0x02|0x20);                     // colocated, same SSID, unsolicited
        neighbor(rnr,131,41,13,apC,0x00,1);                            // not colocated: skipped
        neighbor(rnr,115,36,13,apC,0x40,1);                            // 5 GHz class: skipped
        neighbor(rnr,131,45,2,apC,0x40);                               // too short: skipped
        neighbor(rnr,137,49,16,apC,0x40,1,six::PsdReserved,1U<<13);    // disabled MLD link: skipped
        neighbor(rnr,131,33,13,apA,0x40,0x12345678);                   // duplicate on the same channel
        six::ColocatedList list;
        check(list.parse({beacon(rnr).data(),beacon(rnr).size()})==2 && list.count==2,"two colocated 6 GHz APs");
        const auto &a=list.aps[0],&b=list.aps[1];
        check(a.channel==33 && !std::memcmp(a.bssid,apA,6) && a.shortValid && a.shortSsid==0x12345678 && a.colocatedEss &&
              a.psd==20 && !a.sameSsid && !a.unsolicited,"TBTT info 13: BSSID, short SSID, parameters, PSD");
        check(b.channel==37 && b.sameSsid && b.unsolicited && b.shortValid && b.shortSsid==six::shortSsid(home,4) &&
              b.ssidLength==4 && !std::memcmp(b.ssid,home,4) && b.psd==six::PsdReserved,"TBTT info 8: same SSID takes the reporter's SSID");
        const auto v=beacon(rnr);check(list.parse({v.data(),v.size()})==0 && list.count==2,"a second report adds nothing new");
        auto broken=beacon(rnr);broken[11]=static_cast<uint8_t>(broken[11]|0xf0); // TBTT count 16 overflows
        six::ColocatedList none;check(none.parse({broken.data(),broken.size()})==0 && !none.count,"a malformed RNR discards the report");
        std::vector<uint8_t> nossid={201,0};six::ColocatedList empty;
        check(empty.parse({nossid.data(),nossid.size()})==0,"no SSID element, no colocated APs");
    }

    const uint8_t mac[6]={2,3,4,5,6,7};const auto own=ht::own(3,3,0x1f);wire::ScanRequest out;six::Plan plan;
    BSSupplicantScan r={};r.lease={BS_SUPPLICANT_ABI_VERSION,sizeof(r.lease),7};r.ssidCount=1; // wildcard
    const auto band=openBand();
    // Wildcard scan, no RNR: the PSC channels.
    {
        six::ColocatedList list;
        check(six::build(r,band,list,own,mac,2,out,SupplicantScan::Type::Unassociated,&plan) && out.count==15 && plan.requested==59 && plan.needPsc,"wildcard: 15 PSC channels");
        check(out.channelFlags==six::ChannelPscNoFilter && out.general.flags2==six::Flags2DontToggleAntenna && out.uid==2 &&
              out.aps[0]==10 && out.aps[1]==2 && !out.shortCount && !out.bssidCount,"6 GHz part channel and general flags");
        for(unsigned i=0;i<out.count;++i)check(out.channels[i].flags==six::ChannelBand6 && out.channels[i].iterations==1,"PSC channel, no bitmap");
        // Probe: 6 GHz band segment with rates, HE capabilities, (#673) EHT
        // capabilities with 320 MHz and its MCS triple, HE 6 GHz capabilities.
        const auto &seg=out.bands[2];
        check(seg.offset==55 && seg.length==70 && out.probe[55]==1 && out.probe[65]==255 && out.probe[67]==35 &&
              out.probe[97]==255 && out.probe[98]==21 && out.probe[99]==108 && (out.probe[102]&ht::EhtWidth320In6) &&
              out.probe[120]==255 && out.probe[121]==3 && out.probe[122]==59 && out.common.offset==125,"6 GHz probe segment");
        // #673 cfg80211_6ghz_power_type_valid: regulatory info B3-6 of the 6 GHz control.
        {
            six::Channel lpiOnly;six::Channel all;all.enabled=true;all.noVlpClient=all.noAfcClient=false;
            auto ies=[](int info){std::vector<uint8_t> v;
                if(info>=0)put(v,{255,12,36,0xf4,0x3f,0x02,0x2a,0xfc,0xff,37,static_cast<uint8_t>(2|info<<3),39,0,6});
                else put(v,{255,7,36,0xf4,0x3f,0x00,0x2a,0xfc,0xff});return v;};
            auto valid=[&](int info,const six::Channel &c){const auto v=ies(info);return six::powerTypeValid({v.data(),v.size()},c);};
            check(valid(0,lpiOnly) && valid(3,lpiOnly) && valid(4,lpiOnly) && valid(7,lpiOnly) && valid(8,lpiOnly),"LPI kinds valid without AFC/VLP");
            check(!valid(1,lpiOnly) && valid(1,all) && !valid(2,lpiOnly) && valid(2,all),"SP needs AFC, VLP needs VLP client");
            check(!valid(5,all) && !valid(-1,all),"unset power type invalid");
        }
        check(six::heSixGhzCapability(own)==0x063d,"HE 6 GHz capabilities: 4 us spacing, A-MPDU exponent 7, 3895 MPDU, SM PS off");
        check(!six::build(r,openBand(false),list,own,mac,2,out),"no 6 GHz part without HE");
        uint32_t none[110]={};six::Band closed;closed.mcc(none,110,none,110,ht::Sku11ax);
        check(!six::build(r,closed,list,own,mac,2,out),"no 6 GHz part on a closed map");
        auto nonPsc=r;nonPsc.frequencyCount=1;nonPsc.frequencies[0]=six::frequency(33);
        check(!six::build(nonPsc,band,list,own,mac,2,out,SupplicantScan::Type::Unassociated,&plan) && plan.requested==1,"a non-PSC channel without an RNR is not scanned");
    }
    // Wildcard scan with colocated APs on PSC 37 and non-PSC 33.
    {
        std::vector<uint8_t> rnr;
        neighbor(rnr,131,33,13,apA,0x40,0x12345678);
        neighbor(rnr,131,37,12,apB,0x40|0x20,0x0badcafe);
        six::ColocatedList list;const auto v=beacon(rnr);list.parse({v.data(),v.size()});
        check(six::build(r,band,list,own,mac,1,out,SupplicantScan::Type::Unassociated,&plan) && out.count==16 && plan.colocated==2 && !plan.passive,"PSC channels plus non-PSC 33");
        check(out.shortCount==2 && out.shortSsids[0]==0x12345678 && out.shortSsids[1]==0x0badcafe && out.bssidCount==2 &&
              !std::memcmp(out.bssids[0],apA,6) && !std::memcmp(out.bssids[1],apB,6),"short SSIDs and BSSIDs from the RNR");
        const wire::ScanChannel *c33=nullptr,*c37=nullptr;
        for(unsigned i=0;i<out.count;++i){if(out.channels[i].number==33)c33=&out.channels[i];if(out.channels[i].number==37)c37=&out.channels[i];}
        check(c33 && c33->flags==(six::ChannelBand6|(1U<<16)),"channel 33 probes the short SSID");
        check(c37 && c37->flags==(six::ChannelBand6|six::ChannelUnsolicited|(1U<<1)),"channel 37: unsolicited probe responses, BSSID probe");
    }
    // Directed scan for an SSID in a colocated ESS: only the APs' channels.
    {
        std::vector<uint8_t> rnr;
        neighbor(rnr,131,37,8,apB,0x40|0x10|0x02);
        neighbor(rnr,131,33,13,apA,0x40,six::shortSsid(home,4));
        neighbor(rnr,131,41,13,apC,0x40,1); // another SSID
        six::ColocatedList list;const auto v=beacon(rnr);list.parse({v.data(),v.size()});
        auto d=r;d.ssids[0].length=4;std::memcpy(d.ssids[0].data,home,4);
        check(six::build(d,band,list,own,mac,1,out,SupplicantScan::Type::Unassociated,&plan) && !plan.needPsc && out.count==2 && plan.colocated==2,"directed: AP channels only");
        check(out.shortCount==1 && out.shortSsids[0]==six::shortSsid(home,4) && out.ssids[0].length==4 && out.bssidCount==2 &&
              (out.general.flags&(1U<<6)) && !out.channelFlags,"directed: hidden-SSID probe and short SSID");
        check(out.channels[0].number==37 && (out.channels[0].flags&six::ChannelPscNoListen),"PSC 37 not listened on when the ESS is known");
        check(out.channels[1].number==33 && out.channels[1].flags==(six::ChannelBand6|(1U<<16)),"33 probes the directed short SSID");
    }
    // Many BSSIDs on one PSC channel: beyond 6 the channel is scanned passively.
    {
        std::vector<uint8_t> rnr;
        for(uint8_t i=0;i<7;++i){uint8_t b[6]={0x02,0,0,0,0,static_cast<uint8_t>(0x10+i)};neighbor(rnr,131,37,8,b,0x40);}
        six::ColocatedList list;const auto v=beacon(rnr);list.parse({v.data(),v.size()});
        check(six::build(r,band,list,own,mac,1,out,SupplicantScan::Type::Unassociated,&plan) && plan.colocated==7 && out.bssidCount==7,"seven BSSIDs on 37");
        const wire::ScanChannel *c37=nullptr;for(unsigned i=0;i<out.count;++i)if(out.channels[i].number==37)c37=&out.channels[i];
        check(c37 && c37->flags==(six::ChannelBand6|six::ChannelForcePassive) && plan.passive==1,"more than 6 BSSIDs on a PSC channel: passive");
    }
    // A fragmented scan (high traffic load) allows a PSC channel 3 BSSIDs:
    // three fit and are probed, a fourth turns the channel passive.
    for(uint8_t count:{uint8_t(3),uint8_t(4)}) {
        std::vector<uint8_t> rnr;
        for(uint8_t i=0;i<count;++i){uint8_t b[6]={0x02,0,0,0,0,static_cast<uint8_t>(0x10+i)};neighbor(rnr,131,37,8,b,0x40);}
        six::ColocatedList list;const auto v=beacon(rnr);list.parse({v.data(),v.size()});
        check(six::build(r,band,list,own,mac,1,out,SupplicantScan::Type::Fragmented,&plan) && plan.colocated==count,"fragmented 6 GHz part built");
        check(out.general.maxOut[0]==44 && out.general.suspend[0]==95 && out.general.fragments[0]==3 && (out.general.flags&(1U<<3)),
              "the 6 GHz part carries the fragmented timing");
        const wire::ScanChannel *c37=nullptr;for(unsigned i=0;i<out.count;++i)if(out.channels[i].number==37)c37=&out.channels[i];
        check(c37 && ((c37->flags&six::ChannelForcePassive)!=0)==(count==4) && plan.passive==(count==4?1U:0U),
              "fragmented: more than 3 BSSIDs on a PSC channel is passive");
    }
    // RX descriptor band (iwl_mld_fill_rx_status_band_freq).
    check(six::rxFrequency(0x40,1)==2412 && six::rxFrequency(0x40,14)==2484 && six::rxFrequency(0x00,36)==5180 &&
          six::rxFrequency(0x80,1)==5955 && six::rxFrequency(0x80,37)==6135 && !six::rxFrequency(0x80,2) && !six::rxFrequency(0xc0,1) &&
          !six::rxFrequency(0x40,36),"RX band and channel to frequency");
    nodeHelpers();transmitPower();
    std::printf("PASS SixGhzTests checks=%u\n",checks);
}
