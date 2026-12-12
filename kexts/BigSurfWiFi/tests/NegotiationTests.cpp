// SPDX-License-Identifier: BSD-3-Clause
// HT/VHT negotiation: element parsing, BZ capabilities, width selection and
// byte-level STA/TLC/LINK payload fields against independent literals taken
// from the pinned Linux fw/api layouts (c107 advertises TLC_MNG_CONFIG v6,
// STA_CONFIG v3, LINK_CONFIG v8, PHY_CONTEXT v6, TLC_MNG_UPDATE_NOTIF v4) and
// IEEE 802.11-2020 element formats.
#include "Negotiation.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
using namespace bigsurf::ht;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static std::vector<uint8_t> bytes(const void *p,size_t n){auto *b=static_cast<const uint8_t *>(p);return {b,b+n};}
// NVM MAC SKU: 2.4/5 GHz bands, 11n, 11ac (nvm-reg.h:179-182).
constexpr uint32_t SkuBz=0x0f;

// Element builders for synthetic APs.
static void htCap(std::vector<uint8_t> &v,uint16_t info,uint8_t ampdu,uint8_t mcs0,uint8_t mcs1) {
    uint8_t e[28]={45,26};put16(e+2,info);e[4]=ampdu;e[5]=mcs0;e[6]=mcs1;v.insert(v.end(),e,e+28);
}
static void htOp(std::vector<uint8_t> &v,uint8_t primary,uint8_t param,uint16_t mode=0) {
    uint8_t e[24]={61,22,primary,param};put16(e+4,mode);v.insert(v.end(),e,e+24);
}
static void vhtCap(std::vector<uint8_t> &v,uint32_t info,uint16_t rx) {
    uint8_t e[14]={191,12};put32(e+2,info);put16(e+6,rx);put16(e+10,rx);v.insert(v.end(),e,e+14);
}
static void vhtOp(std::vector<uint8_t> &v,uint8_t width,uint8_t c0,uint8_t c1=0) {
    const uint8_t e[7]={192,5,width,c0,c1,0xfc,0xff};v.insert(v.end(),e,e+7);
}
// WMM parameter element: records in ACI order BE,BK,VI,VO with typical AP values.
static void wmmParam(std::vector<uint8_t> &v,bool acmVo=false,uint8_t beEcw=0xa4) {
    const uint8_t e[26]={221,24,0,0x50,0xf2,2,1,1,0x81,0,
        0x03,beEcw,0,0, 0x27,0xa4,0,0, 0x42,0x43,0x5e,0, static_cast<uint8_t>(0x62|(acmVo?0x10:0)),0x32,0x2f,0};
    v.insert(v.end(),e,e+26);
}
static void wmmInfo(std::vector<uint8_t> &v) {const uint8_t e[9]={221,7,0,0x50,0xf2,2,0,1,0};v.insert(v.end(),e,e+9);}
static Elements parse(const std::vector<uint8_t> &v){Elements e;e.parse({v.data(),v.size()});return e;}

static Permission table[197];
static const uint8_t numbers[51]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,36,40,44,48,52,56,60,64,68,72,76,80,84,88,92,96,
    100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165,169,173,177,181};
static void allowAll(uint32_t capabilities=RegulatoryAllow80) {
    for(auto &p:table)p=Permission();
    for(unsigned i=0;i<51;++i)table[numbers[i]]=permission(numbers[i],i,0xf0f,numbers[i]!=14,capabilities);
}
static Chandef choose(unsigned control,const std::vector<uint8_t> &v,uint32_t sku=SkuBz) {return select(control,parse(v),table,own(3,3,sku));}

static void elements() {
    std::vector<uint8_t> v={0,3,'A','P','1'};
    htCap(v,0x19ef,0x17,0xff,0xff);htOp(v,36,5,0x0004);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    const uint8_t erp[]={42,1,2};v.insert(v.end(),erp,erp+3);
    htOp(v,40,7); // duplicate: first instance wins
    v.push_back(221); // net80211 saves one byte past the body
    const auto e=parse(v);
    check(e.htCap.present && e.htCap.info==0x19ef && e.htCap.ampdu==0x17 && e.htCap.mcs[0]==0xff && e.htCap.mcs[1]==0xff,"HT capabilities fields");
    check(e.htOp.present && e.htOp.primary==36 && e.htOp.param==5 && e.htOp.mode==4,"first HT operation kept");
    check(e.vhtCap.present && e.vhtCap.info==0x0f8b69b2 && e.vhtCap.rxMcs==0xfffa,"VHT capabilities fields");
    check(e.vhtOp.present && e.vhtOp.width==1 && e.vhtOp.center0==42 && !e.vhtOp.center1,"VHT operation fields");
    check(e.wmm.present && e.wmm.parameter && e.wmm.seen==15 && e.wmm.ac[0].aifsn==3 && e.wmm.ac[1].aifsn==7 &&
          e.wmm.ac[2].ecwMin==3 && e.wmm.ac[2].ecwMax==4 && e.wmm.ac[2].txop==94 && e.wmm.ac[3].txop==47,"WMM AC records by ACI");
    check(e.erpPresent && e.erp==2,"ERP information");
    std::vector<uint8_t> shortHt={45,25};shortHt.resize(27);
    check(!parse(shortHt).htCap.present,"undersized HT capabilities ignored");
    std::vector<uint8_t> truncated={45,26,0xef,0x19};check(!parse(truncated).htCap.present,"truncated element ends the walk");
    std::vector<uint8_t> info;wmmInfo(info);const auto w=parse(info);
    check(w.wmm.present && !w.wmm.parameter,"WMM information element is WMM without parameters");
    std::vector<uint8_t> wrongOui={221,7,0,0x50,0xf2,4,0,1,0};check(!parse(wrongOui).wmm.present,"WPS is not WMM");
    check(!parse({}).htCap.present,"empty element list");
}

static void capabilities() {
    const auto o=own(3,3,SkuBz);
    // iwl_init_ht_hw_capab for BZ FM, 2x2: DSSSCCK40|RXSTBC1|TXSTBC|LDPC|SGI20|
    // 20/40|SGI40 = 0x11e3 (no greenfield, MAX_AMSDU withheld for 4K RBs).
    // A-MPDU: IEEE80211_HT_MAX_AMPDU_64K (3) | IEEE80211_HT_MPDU_DENSITY_4
    // (4 us = 5, net80211 IEEE80211_AMPDU_PARAM_SS_4) << 2 = 0x17.
    check(o.ht && o.vht && o.htInfo==0x11e3 && o.ampdu==0x17,"HT capability info and A-MPDU 64K/density 4 us");
    check(o.mcs[0]==0xff && o.mcs[1]==0xff && u16(o.mcs+10)==300 && o.mcs[12]==1,"two-stream MCS set, 300 Mbps, TX defined");
    // iwl_init_vht_hw_capab: SGI80|RXSTBC1|SU BFee|STS 3|A-MPDU exp 7|MU BFee|RXLDPC|TXSTBC; MPDU 3895.
    check(o.vhtInfo==0x039071b0 && o.vhtRxMcs==0xfffa && o.vhtTxMcs==0xfffa && o.vhtTxHighest==0x2000,"VHT capabilities");
    const auto one=own(1,1,SkuBz);
    check(one.htInfo==0x1163 && one.mcs[1]==0 && u16(one.mcs+10)==150,"one chain: no TX STBC, one stream");
    check((one.vhtInfo&(VhtRxAntennaPattern|VhtTxAntennaPattern))==(VhtRxAntennaPattern|VhtTxAntennaPattern) &&
          !(one.vhtInfo&VhtTxStbc) && one.vhtRxMcs==0xfffe,"one chain VHT patterns and NSS1 map");
    const auto mixed=own(1,3,SkuBz);check(mixed.mcs[12]==(1|2|0),"TX/RX stream difference advertised");
    // SKU gating (iwl-nvm-utils.c:54-63, iwl-nvm-parse.c:487-490).
    const auto noHt=own(3,3,0x3);check(!noHt.ht && !noHt.vht && !noHt.htInfo,"no 11n SKU: no HT capabilities");
    const auto noVht=own(3,3,0x7);check(noVht.ht && !noVht.vht && !noVht.vhtInfo,"no 11ac SKU: HT only");
    const auto siso=own(3,3,SkuBz|SkuMimoDisabled);
    check(siso.mcs[1]==0 && u16(siso.mcs+10)==150 && siso.mcs[12]==(1|2|(1<<2)),"MIMO disabled: one RX stream, TX/RX differ");
    check((siso.vhtInfo&VhtTxAntennaPattern) && (siso.vhtInfo&VhtRxAntennaPattern) && siso.vhtRxMcs==0xfffe,"MIMO disabled VHT: SISO");
}

static void permissions() {
    // NVM index parity on 5 GHz: 36 (index 14) plus, 40 minus; 2.4 GHz 1..9 plus, 5..13 minus.
    auto p=permission(36,14,0x60f,true,RegulatoryAllow80);check(p.plus && !p.minus && p.eighty,"channel 36 HT40+ and 80");
    p=permission(40,15,0x60f,true,RegulatoryAllow80);check(!p.plus && p.minus,"channel 40 HT40-");
    p=permission(1,0,0x20f,true,RegulatoryAllow80);check(p.plus && !p.minus && !p.eighty,"channel 1 HT40+ only");
    p=permission(7,6,0x20f,true,RegulatoryAllow80);check(p.plus && p.minus,"channel 7 both directions");
    p=permission(13,12,0x20f,true,RegulatoryAllow80);check(!p.plus && p.minus,"channel 13 HT40- only");
    p=permission(36,14,0x00f,true,RegulatoryAllow80);check(!p.plus && !p.minus && !p.eighty,"no width bits: 20 MHz only");
    p=permission(36,14,0x60f,false,RegulatoryAllow80);check(!p.enabled && !p.plus && !p.eighty,"disabled channel grants nothing");
    p=permission(36,14,0x60f,true,0);check(p.plus && !p.eighty,"REG_CAPA without 80 MHz: no 80 MHz on 5 GHz");
    p=permission(149,42,0x60f,true,RegulatoryAllow80);check(p.plus,"channel 149 (index 42) HT40+");
    Regulatory r;const uint32_t flags[3]={1,0x601,0x201};r.apply(flags,3,0x10);
    check(r.valid && r.flags[1]==0x601 && !r.flags[3] && r.capabilities==0x10,"applied MCC map, absent entries zero");
    r.reset();check(!r.valid && !r.flags[1],"regulatory reset");
}

static void widths() {
    allowAll();
    std::vector<uint8_t> v;htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,1,5);wmmParam(v);
    auto c=choose(1,v);
    check(c.mode==Mode::Ht && c.width==40 && c.control==1 && c.center==3,"2.4 GHz HT40+");
    check(c.phyWidth()==1 && c.controlPosition()==0,"HT40+ control below center: CTRL_POS_BELOW");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,6,7);wmmParam(v);
    c=choose(6,v);check(c.width==40 && c.center==4 && c.controlPosition()==4,"2.4 GHz HT40- control above");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,11,5);wmmParam(v);
    c=choose(11,v);check(c.mode==Mode::Ht && c.width==20 && c.center==11,"channel 11 has no HT40+ permission");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,1,5);
    c=choose(1,v);check(c.mode==Mode::Legacy && c.width==20,"no WMM: legacy, as mac80211");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,2,5);wmmParam(v);
    c=choose(1,v);check(c.mode==Mode::Legacy,"wrong HT primary channel: legacy");
    v.clear();wmmParam(v);c=choose(36,v);check(c.mode==Mode::Legacy && c.width==20,"WMM-only AP is legacy");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,1,6);wmmParam(v);
    c=choose(1,v);check(c.mode==Mode::Ht && c.width==20,"reserved secondary offset: HT20");
    // VHT 80 on 36..48.
    const unsigned positions[4][2]={{36,1},{40,0},{44,4},{48,5}};
    for(auto &pos:positions) {
        v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);
        htOp(v,static_cast<uint8_t>(pos[0]),(pos[0]==36||pos[0]==44)?5:7);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
        c=choose(pos[0],v);
        check(c.mode==Mode::Vht && c.width==80 && c.center==42 && c.phyWidth()==2,"VHT 80 MHz on the 42 block");
        check(c.controlPosition()==pos[1],"80 MHz control position follows _iwl_mld_get_fw_ctrl_pos");
    }
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42,50);wmmParam(v);
    c=choose(36,v);check(c.width==80 && c.center==42,"160 MHz (new encoding) reduced to primary 80");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,2,50);wmmParam(v);
    c=choose(36,v);check(c.width==80 && c.center==42,"deprecated 160 MHz encoding reduced to primary 80");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,0,0);wmmParam(v);
    c=choose(36,v);check(c.mode==Mode::Vht && c.width==40 && c.center==38,"VHT USE_HT: VHT at HT width");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,58);wmmParam(v);
    c=choose(36,v);check(c.mode==Mode::Ht && c.width==40,"invalid VHT center: HT kept");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,0);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    c=choose(36,v);check(c.mode==Mode::Vht && c.width==80,"HT20 is compatible with VHT 80");
    v.clear();htCap(v,0x01ef,0x1b,0xff,0xff);htOp(v,6,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    c=choose(6,v);check(c.mode==Mode::Ht && c.width==40,"no VHT on 2.4 GHz");
    // SKU limits.
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    c=choose(36,v,0x7);check(c.mode==Mode::Ht && c.width==40,"11n-only SKU stays HT40 on a VHT AP");
    c=choose(36,v,0x3);check(c.mode==Mode::Legacy && c.width==20,"no-11n SKU is legacy");
    // Regulatory downgrades.
    table[48].eighty=false;c=choose(36,v);
    // util.c ieee80211_chandef_downgrade 80 -> 40 leaves VHT for HT (#671 fix).
    check(c.mode==Mode::Ht && c.width==40 && c.center==38,"NO_80MHZ on a subchannel: primary 40, HT");
    table[40].enabled=false;c=choose(36,v);
    check(c.mode==Mode::Ht && c.width==20 && c.center==36,"disabled secondary: 20 MHz, VHT downgraded to HT as mac80211");
    allowAll(0);c=choose(36,v);check(c.mode==Mode::Ht && c.width==40,"REG_CAPA without 80 MHz: downgraded to HT40");
    allowAll();table[44].plus=false;
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,44,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    c=choose(44,v);check(c.width==80,"80 MHz does not check the control's HT40 flag");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,44,5);wmmParam(v);
    c=choose(44,v);check(c.width==20,"HT40+ refused by control channel flag");
    allowAll();
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,40,5);wmmParam(v);
    c=choose(40,v);check(c.width==20,"5 GHz HT40+ on an odd NVM index is not permitted");
    check(sameChandef(c,c) && !sameChandef(c,legacy(40)),"chandef comparison");
    check(downgrade(legacy(40)).width==20 && legacy(6).center==6 && legacy(6).mode==Mode::Legacy,"legacy chandef");
}

static void requestElements() {
    const auto o=own(3,3,SkuBz);allowAll();
    std::vector<uint8_t> v;htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,1,5);wmmParam(v);
    auto bss=parse(v);auto c=select(1,bss,table,o);
    RequestElements r;r.build(o,bss,c);
    // mac80211 ieee80211_ie_build_ht_cap: cap 0x11e3 | SM PS disabled (0xc)
    // = 0x11ef, A-MPDU 0x17, MCS ff ff, rx_highest 300, tx_params 1.
    const uint8_t ht40[28]={45,26,0xef,0x11,0x17,0xff,0xff,0,0,0,0,0,0,0,0,0x2c,0x01,1};
    check(r.haveHt && !r.haveVht && r.haveWmm && bytes(r.ht,28)==bytes(ht40,28),"HT capabilities element at 40 MHz");
    const uint8_t wmm[9]={221,7,0,0x50,0xf2,2,0,1,0};check(bytes(r.wmm,9)==bytes(wmm,9),"WMM information element");
    check(r.htBytes().size==28 && r.wmmBytes().size==9 && !r.vhtBytes().data,"element byte views");
    v.clear();htCap(v,0x01ef,0x17,0xff,0xff);htOp(v,11,5);wmmParam(v);bss=parse(v);c=select(11,bss,table,o);r.build(o,bss,c);
    check(u16(r.ht+2)==0x11ad,"20 MHz connection clears 20/40 and SGI40");
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    bss=parse(v);c=select(36,bss,table,o);r.build(o,bss,c);
    // AP 0x0f8b69b2 has SU beamformer (bit 11) and MU beamformer (bit 19).
    const uint8_t vht[14]={191,12,0xb0,0x71,0x90,0x03,0xfa,0xff,0,0,0xfa,0xff,0,0x20};
    check(r.haveVht && bytes(r.vht,14)==bytes(vht,14),"VHT capabilities element");
    bss.vhtCap.info=0x0f8b61b2&~(VhtSuBeamformer|VhtMuBeamformer);r.build(o,bss,c);
    check(!(u32(r.vht+2)&(VhtSuBeamformee|VhtMuBeamformee)),"no beamformee towards a non-beamformer AP");
    bss.vhtCap.info=VhtSuBeamformer;r.build(o,bss,c);
    check((u32(r.vht+2)&VhtSuBeamformee) && !(u32(r.vht+2)&VhtMuBeamformee),"MU beamformee only towards an MU beamformer");
    v.clear();v.push_back(0);v.push_back(0);bss=parse(v);c=select(36,bss,table,o);r.build(o,bss,c);
    check(!r.haveHt && !r.haveVht && !r.haveWmm && !r.htBytes().data,"legacy AP: no HT/VHT/WMM elements");
    v.clear();wmmParam(v);bss=parse(v);c=select(36,bss,table,o);r.build(o,bss,c);
    check(!r.haveHt && r.haveWmm,"WMM on a legacy-rate association, as mac80211");
    check(beforeHt(48) && beforeHt(55) && !beforeHt(127) && beforeVht(127) && !beforeVht(244) && !beforeVht(221) && !beforeVht(48),
          "mac80211 element split lists");
}

// TLC_MNG_CONFIG_CMD v6 byte model from fw/api/rs.h iwl_tlc_config_cmd:
// sta_mask 0, phy_id 4, max_ch_width 8, mode 9, chains 10, sgi 11, flags 12,
// non_ht_rates 14, ht_rates[nss][bw] 16 + (nss*3 + bw)*4, max_mpdu_len 40.
static std::vector<uint8_t> linuxTlc(uint8_t width,uint8_t mode,uint8_t chains,uint8_t sgi,uint16_t flags,
                                     uint16_t legacyRates,uint32_t nss1,uint32_t nss2,uint16_t mpdu) {
    std::vector<uint8_t> p(44);put32(p.data(),1);p[8]=width;p[9]=mode;p[10]=chains;p[11]=sgi;
    put16(p.data()+12,flags);put16(p.data()+14,legacyRates);put32(p.data()+16,nss1);put32(p.data()+28,nss2);put16(p.data()+40,mpdu);
    return p;
}
static void negotiation() {
    const auto o=own(3,3,SkuBz);allowAll();
    // HT 2x2 AP on 2.4 GHz at 40 MHz: AP info 0x19ef (LDPC, 20/40, SMPS off, SGI20/40, TX STBC,
    // RX STBC 1, MAX_AMSDU, DSSS/CCK40), A-MPDU factor 3 density 5.
    std::vector<uint8_t> v;htCap(v,0x19ef,0x17,0xff,0xff);htOp(v,1,5,0x0003);wmmParam(v);
    auto bss=parse(v);auto c=select(1,bss,table,o);auto p=peer(o,bss,c.mode,true);
    check(p.ht && !p.vht && p.wme && p.rxNss==2 && p.bandwidth==40 && p.smps==Smps::Off,"HT peer intersection");
    check(p.htInfo==0x19ef && p.ampduFactor==3 && p.ampduDensity==5 && p.maxAmsdu==4095,"HT caps, A-MPDU params, HT_BA A-MSDU cap");
    wire::StationConfiguration sta={};stationFields(sta,p);
    const auto s=bytes(&sta,sizeof(sta));
    check(u32(s.data()+40)==1 && u32(s.data()+44)==0 && u32(s.data()+56)==5 && u32(s.data()+60)==3 &&
          u32(s.data()+64)==128 && u32(s.data()+68)==0,"STA_CONFIG v3 mimo/protection/spacing/size/sp_length/uapsd offsets");
    auto t=rates(p,0xfff,c,false,o);
    check(bytes(&t,sizeof(t))==linuxTlc(0,1,3,3,3,0xfff,0xff,0xff,4095),"HT TLC before authorization: 20 MHz, STBC|LDPC, SGI20/40");
    t=rates(p,0xfff,c,true,o);check(t.width==1,"authorized HT TLC uses 40 MHz");
    // SMPS static AP, one stream TX limited.
    bss.htCap.info=0x0062;p=peer(o,bss,c.mode,true);
    check(p.smps==Smps::Static && !(p.htInfo&HtLdpc) && p.maxAmsdu==3839,"static SMPS HT AP without LDPC/MAX_AMSDU");
    t=rates(p,0xff0,c,true,o);
    check(bytes(&t,sizeof(t))==linuxTlc(1,1,3,3,0,0xff0,0xff,0,3839),"static SMPS: no NSS2 rates, RX STBC 1 not set");
    sta={};stationFields(sta,p);check(sta.mimo==0 && sta.mimoProtection==0,"static SMPS forces SISO");
    bss.htCap.info=0x0066;p=peer(o,bss,c.mode,true);sta={};stationFields(sta,p);
    check(p.smps==Smps::Dynamic && sta.mimo==1 && sta.mimoProtection==1,"dynamic SMPS protection");
    // VHT 80 MHz 2x2 AP on 5 GHz.
    v.clear();htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x0f8b69b2,0xfffa);vhtOp(v,1,42);wmmParam(v);
    bss=parse(v);c=select(36,bss,table,o);p=peer(o,bss,c.mode,true);
    check(p.vht && p.rxNss==2 && p.bandwidth==80 && p.maxAmsdu==11454 && p.vhtRxMcs==0xfffa,"VHT peer intersection");
    check(p.vhtInfo==0x038001b2,"VHT peer caps: MPDU, A-MPDU exp, RXLDPC, SGI80, STBC both ways");
    sta={};stationFields(sta,p);check(sta.ampduSize==7 && sta.ampduSpacing==6,"VHT A-MPDU exponent overrides HT factor");
    t=rates(p,0xff0,c,true,o);
    check(bytes(&t,sizeof(t))==linuxTlc(2,2,3,7,3,0xff0,0x3ff,0x3ff,11454),"VHT TLC: 80 MHz, MCS0-9 for NSS1/2, SGI20/40/80");
    // VHT AP limited to MCS 0-7 on NSS2 at 20 MHz: no MCS9 at 20 MHz (tlc.c:211-212).
    v.clear();htCap(v,0x082c,0x1b,0xff,0xff);htOp(v,36,0);vhtCap(v,0x03800000,0xfff2);vhtOp(v,0,0);wmmParam(v);
    bss=parse(v);c=select(36,bss,table,o);p=peer(o,bss,c.mode,true);
    check(c.width==20 && p.vht && p.bandwidth==80 && p.vhtRxMcs==0xfff2,"VHT20 peer with NSS2 MCS 0-7");
    t=rates(p,0xff0,c,true,o);check(t.width==0 && t.htRates[0][0]==0x1ff && t.htRates[1][0]==0xff && t.sgi==1 && t.flags==0,"VHT20 masks");
    sta={};stationFields(sta,p);check(sta.ampduSize==7,"A-MPDU exponent 7 is below the 4M limit");
    // Legacy AP: NON_HT TLC with the NVM TX chains, mandatory MPDU size.
    v.clear();bss=parse(v);c=select(36,bss,table,o);p=peer(o,bss,c.mode,false);
    check(!p.ht && !p.vht && !p.wme && p.rxNss==1,"legacy peer");
    t=rates(p,0xff0,c,true,o);check(bytes(&t,sizeof(t))==linuxTlc(0,0,3,0,0,0xff0,0,0,3839),"legacy TLC v6 payload");
    sta={};stationFields(sta,p);check(!sta.mimo && !sta.ampduSize && !sta.ampduSpacing && !sta.spLength,"legacy STA fields");
    const auto single=own(1,1,SkuBz);t=rates(Peer(),0xff0,legacy(36),false,single);
    check(bytes(&t,sizeof(t))==linuxTlc(0,0,1,0,0,0xff0,0,0,3839),"pre-association TLC: NON_HT, chain A");
    // An HT association whose response lacks HT capabilities stays legacy.
    v.clear();wmmParam(v);bss=parse(v);p=peer(o,bss,Mode::Ht,true);check(!p.ht && p.wme,"response without HT: no HT rates");
}

static void effectiveElements() {
    std::vector<uint8_t> beacon;htCap(beacon,0x19ef,0x17,0xff,0xff);htOp(beacon,36,5,2);vhtCap(beacon,0x0f8b69b2,0xfffa);vhtOp(beacon,1,42);
    wmmParam(beacon);const uint8_t erp[]={42,1,6};beacon.insert(beacon.end(),erp,erp+3);
    std::vector<uint8_t> response;wmmParam(response);
    auto e=effective(parse(response),parse(beacon),Mode::Vht);
    check(e.htCap.present && e.htOp.mode==2 && e.vhtCap.present && e.wmm.parameter && e.erpPresent,"missing HT/VHT recovered from the beacon");
    e=effective(parse(response),parse(beacon),Mode::Ht);check(e.htCap.present && !e.vhtCap.present,"no VHT recovery on an HT link");
    e=effective(parse(response),parse(beacon),Mode::Legacy);check(!e.htCap.present && e.erpPresent,"legacy keeps only ERP");
    std::vector<uint8_t> full;htCap(full,0x0062,0x17,0xff,0);htOp(full,36,5,0);wmmParam(full);
    e=effective(parse(full),parse(beacon),Mode::Ht);check(e.htCap.info==0x0062 && e.htOp.mode==0,"response elements win");
    check(ctsProtection(e) && !shortPreamble(e,0x20) && shortPreamble(Elements(),0x20) && !shortPreamble(Elements(),0),
          "ERP protection and Barker preamble");
    check(shortSlot(0,36) && !shortSlot(0,6) && shortSlot(0x400,6),"short slot always on 5 GHz");
}

static void linkFields() {
    std::vector<uint8_t> v;htCap(v,0x19ef,0x17,0xff,0xff);htOp(v,1,5,0x0002);wmmParam(v,true);
    allowAll();const auto o=own(3,3,SkuBz);auto bss=parse(v);auto c=select(1,bss,table,o);auto p=peer(o,bss,c.mode,true);
    auto q=linkQos(p,bss,c,false);
    // fw AC BK,BE,VI,VO: cw from ECW, txop*32, fifo BIT(ac).
    check(q.ac[0].cwMin==15 && q.ac[0].cwMax==1023 && q.ac[0].aifs==7 && q.ac[0].fifo==1 && q.ac[0].txop==0,"BK from ACI 1");
    check(q.ac[1].cwMin==15 && q.ac[1].cwMax==1023 && q.ac[1].aifs==3 && q.ac[1].fifo==2,"BE from ACI 0");
    check(q.ac[2].cwMin==7 && q.ac[2].cwMax==15 && q.ac[2].aifs==2 && q.ac[2].txop==94*32 && q.ac[2].fifo==4,"VI");
    check(q.ac[3].cwMin==3 && q.ac[3].cwMax==7 && q.ac[3].aifs==2 && q.ac[3].txop==47*32 && q.ac[3].fifo==8,"VO");
    check(q.flags==3,"UPDATE_EDCA | TGN");
    check(q.protection==6,"20 MHz protection mode at 40 MHz: HT|FAT");
    bss.htOp.mode=2;c.width=20;q=linkQos(p,bss,c,true);check(q.protection==1,"20 MHz protection mode at 20 MHz; ERP CTS");
    bss.htOp.mode=1;q=linkQos(p,bss,c,false);check(q.protection==6,"non-member protection");
    bss.htOp.mode=3;q=linkQos(p,bss,c,false);check(q.protection==6,"non-HT mixed protection");
    bss.htOp.mode=0;q=linkQos(p,bss,c,false);check(q.protection==0,"no protection");
    v.clear();htCap(v,0x19ef,0x17,0xff,0xff);htOp(v,1,5);wmmParam(v,false,0x40);bss=parse(v);
    q=linkQos(p,bss,c,false);check(q.ac[1].aifs==3 && q.ac[1].cwMin==15 && q.ac[0].aifs==7 && q.flags==3,"invalid WMM params: QoS defaults");
    Peer legacyPeer;Elements none;
    q=linkQos(legacyPeer,none,legacy(36),false);
    check(q.flags==0 && q.protection==0 && q.ac[1].cwMin==15 && q.ac[1].aifs==2 && q.ac[3].fifo==8,"legacy non-QoS defaults unchanged");
}

static void rates() {
    uint8_t n[20]={};put32(n+4,3);put32(n+8,0x00010000|0x300|0x1000|0x29);put32(n+12,3000);put32(n+16,0x41);
    TlcUpdate u;check(!u.parse({n,20},3) && !u.parse({n,19},4),"TLC notif v4 only, full size");
    check(u.parse({n,20},4) && u.flags==3 && u.amsduSize==3000 && u.amsduEnabled==0x41,"TLC update fields");
    // rate_n_flags v3: VHT (3<<8), 80 MHz (2<<11), LDPC (bit 16), NSS2 (bit 5), MCS 9.
    auto r=rateInfo(u.rate);
    check(r.format==3 && r.mcs==9 && r.nss==2 && r.width==80 && r.ldpc && !r.sgi && r.kbps==780000,"VHT80 MCS9 NSS2 LGI 780 Mbps");
    r=rateInfo(u.rate|(1U<<20));check(r.sgi && r.kbps==866666,"SGI 866.7 Mbps");
    r=rateInfo(0x0200|0x0800|0x20|7|(1U<<20));check(r.format==2 && r.mcs==15 && r.width==40 && r.sgi && r.kbps==300000,"HT40 MCS15 SGI 300 Mbps");
    r=rateInfo(0x0200|7);check(r.mcs==7 && r.kbps==65000,"HT20 MCS7 65 Mbps");
    r=rateInfo(0x0100|7|0x0800);check(r.format==1 && r.mcs==7 && r.width==20 && r.kbps==54000,"legacy OFDM 54 Mbps, width forced 20");
    r=rateInfo(3);check(r.format==0 && r.kbps==11000,"CCK 11 Mbps");
    // HE (4<<8), rate_n_flags v3: 802.11ax Tables 27-111.. values.
    r=rateInfo(0x0400|0x1000|0x20|11);check(r.format==4 && r.mcs==11 && r.nss==2 && r.width==80 && r.gi==8 && r.kbps==1200980,"HE80 MCS11 2 SS 0.8 us 1201 Mbps");
    r=rateInfo(0x0400|0x1000|0x20|11|(4U<<20));check(r.gi==8 && r.kbps==1200980,"4x LTF + 0.8 us");
    r=rateInfo(0x0400|0x1000|0x20|11|(2U<<20));check(r.gi==16 && r.kbps==1134259,"2x LTF + 1.6 us 1134 Mbps");
    r=rateInfo(0x0400|0x1000|0x20|11|(3U<<20));check(r.gi==32 && r.kbps==1020833,"4x LTF + 3.2 us 1021 Mbps");
    r=rateInfo(0x0400|7);check(r.width==20 && r.kbps==86029,"HE20 MCS7 1 SS 86.0 Mbps");
    r=rateInfo(0x0400|0x0800|(1U<<18));check(r.dcm && r.width==40 && r.kbps==8602,"HE40 MCS0 DCM 8.6 Mbps");
    r=rateInfo(0x0400|0x1000|9|(3U<<23));check(r.heType==3 && r.gi==16,"trigger-based field 0 is 1.6 us");
    r=rateInfo(0x0400|12);check(r.format==4 && !r.kbps,"HE MCS 12 is not an HE rate");
    // #671 EHT (format 5): 20 MHz MCS 7 0.8 us 86.0 Mbps; 320 MHz (width 4)
    // 2 SS MCS 13 4096-QAM 5764.7 Mbps; GI field 3 is 3.2 us; MCS 14 no rate.
    r=rateInfo(0x0500|7);check(r.format==5 && r.width==20 && r.gi==8 && r.kbps==86029,"EHT20 MCS 7 86.0 Mbps");
    r=rateInfo(0x0500|(4U<<11)|0x20|13);check(r.width==320 && r.nss==2 && r.mcs==13 && r.kbps==5764705,"EHT320 2 SS MCS 13 5764.7 Mbps");
    r=rateInfo(0x0500|(2U<<11)|11|(3U<<20));check(r.width==80 && r.gi==32 && r.kbps==510416,"EHT80 MCS 11 3.2 us 510.4 Mbps");
    r=rateInfo(0x0500|(1U<<20)|(3U<<23));check(r.gi==16,"EHT GI field 1 is 1.6 us");
    r=rateInfo(0x0500|14);check(r.format==5 && !r.kbps,"EHT MCS 14 has no rate here");
}

static void linkState() {
    allowAll();const auto o=own(3,3,SkuBz);Link l;
    check(sameChandef(l.phy(6),legacy(6)) && !l.qosData(),"no selection: legacy PHY");
    std::vector<uint8_t> beacon;htCap(beacon,0x09ef,0x1b,0xff,0xff);htOp(beacon,36,5,1);vhtCap(beacon,0x0f8b69b2,0xfffa);vhtOp(beacon,1,42);wmmParam(beacon);
    l.select(o,{beacon.data(),beacon.size()},36,table);
    check(l.selected && l.chandef.mode==Mode::Vht && l.chandef.width==80 && l.request.haveVht && l.request.haveWmm,"selection from scan elements");
    check(sameChandef(l.phy(36),l.chandef) && sameChandef(l.phy(40),legacy(40)),"PHY chandef only for the selected control channel");
    std::vector<uint8_t> response;htCap(response,0x09ef,0x1b,0xff,0xff);htOp(response,36,5,1);wmmParam(response);
    l.associate(o,{response.data(),response.size()});
    check(l.associated && l.peer.vht && l.peer.wme && l.qosData() && l.qos.protection==6 && (l.qos.flags&1),
          "association: VHT recovered from beacon, QoS, protection");
    l.reset();check(!l.selected && !l.associated && !l.request.haveHt,"reset forgets the association");
    l.select(o,{nullptr,0},6,table);check(l.selected && l.chandef.mode==Mode::Legacy && !l.request.haveWmm,"no scan elements: legacy");
}

// #90: HE/EHT elements of a BSS (802.11ax-2021 9.4.2.248/249, 802.11be
// 9.4.2.311/313), literal bytes: ID 255, length, extension ID, body.
static void wideElements() {
    // HE Capabilities: MAC 6, PHY 11 (B0 0x0c: 40/80 and 160 in 5 GHz),
    // <=80 rx 0xfffa (2 SS MCS 0-11) tx 0xfffa, 160 rx 0xfffe tx 0xfffe.
    const uint8_t heCap[]={255,26,35, 1,2,3,4,5,6, 0x0c,0,0,0,0,0,0,0,0,0,0, 0xfa,0xff,0xfa,0xff, 0xfe,0xff,0xfe,0xff};
    // HE Operation: params with B14 VHT info and B17 6 GHz info, BSS color,
    // basic MCS, VHT info {1,42,0}, 6 GHz {primary 37, control 3 (160),
    // CCFS0 39, CCFS1 47, min rate 6}.
    const uint8_t heOp[]={255,15,36, 0x00,0x40,0x02, 0x11, 0xfc,0xff, 1,42,0, 37,0x03,39,47,6};
    // EHT Capabilities: MAC 2, PHY 9 (octet 0 B1: 320 MHz in 6 GHz), and
    // with HE 40/80 and 160 plus EHT 320 three MCS/NSS triples (#671).
    const uint8_t ehtCap[]={255,21,108, 0,0, 0x02,0,0,0,0,0,0,0,0, 0x22,0x22,0x22, 0x22,0x22,0x22, 0x22,0x22,0x22};
    // EHT Operation: params B0, basic MCS 4, info {control 4 (320), 31, 63}.
    const uint8_t ehtOp[]={255,9,106, 0x01, 0x11,0x11,0x11,0x11, 0x04,31,63};
    std::vector<uint8_t> v;v.insert(v.end(),heCap,heCap+sizeof(heCap));v.insert(v.end(),heOp,heOp+sizeof(heOp));
    v.insert(v.end(),ehtCap,ehtCap+sizeof(ehtCap));v.insert(v.end(),ehtOp,ehtOp+sizeof(ehtOp));
    Elements e;e.parse({v.data(),v.size()});
    check(e.heCap.present && e.heCap.widths==0x0c && e.heCap.rxMcs80==0xfffa && e.heCap.txMcs80==0xfffa && e.heCap.rxMcs160==0xfffe,"HE capabilities with a 160 MHz map");
    check(e.heOp.present && e.heOp.params==0x11024000 && e.heOp.basicMcs==0xfffc && e.heOp.vht[1]==42 && e.heOp.sixGhz.present && e.heOp.sixGhz.primary==37 && e.heOp.sixGhz.width==3 &&
          e.heOp.sixGhz.center0==39 && e.heOp.sixGhz.center1==47,"HE operation 6 GHz information after the VHT information");
    check(e.ehtCap.present && (e.ehtCap.phy[0]&EhtWidth320In6) && e.ehtCap.mcsLength==9 && e.ehtOp.present && e.ehtOp.info && e.ehtOp.width==4 &&
          e.ehtOp.center0==31 && e.ehtOp.center1==63,"EHT capabilities and 320 MHz operation");
    // A 160 MHz width bit without its MCS map, a 6 GHz bit without its
    // information and EHT information without its bytes are undersized.
    const uint8_t shortCap[]={255,22,35, 1,2,3,4,5,6, 0x08,0,0,0,0,0,0,0,0,0,0, 0xfa,0xff,0xfa,0xff};
    const uint8_t shortOp[]={255,7,36, 0x00,0x00,0x02, 0x11, 0xfc,0xff};
    const uint8_t shortEht[]={255,6,106, 0x01, 0x11,0x11,0x11,0x11};
    std::vector<uint8_t> w;w.insert(w.end(),shortCap,shortCap+sizeof(shortCap));w.insert(w.end(),shortOp,shortOp+sizeof(shortOp));
    w.insert(w.end(),shortEht,shortEht+sizeof(shortEht));
    e.parse({w.data(),w.size()});check(!e.heCap.present && !e.heOp.present && !e.ehtOp.present,"undersized HE/EHT elements ignored");
    // HE operation without optional parts: no 6 GHz information.
    const uint8_t plainOp[]={255,7,36, 0x00,0x00,0x00, 0x11, 0xfc,0xff};
    e.parse({plainOp,sizeof(plainOp)});check(e.heOp.present && !e.heOp.sixGhz.present && !e.heCap.present,"5 GHz HE operation");
    // A VHT-only BSS (the owner's network today) parses no HE/EHT.
    std::vector<uint8_t> vht;htCap(vht,0x1ef,0x17,0xff,0xff);htOp(vht,48,7);vhtCap(vht,0x038001b0,0xfffa);vhtOp(vht,1,42);
    e.parse({vht.data(),vht.size()});check(e.vhtOp.present && !e.heCap.present && !e.heOp.present && !e.ehtCap.present && !e.ehtOp.present,"VHT BSS has no HE/EHT");
}
// #90: the regulatory readout from an MCC response.
static void wideRegulatory() {
    // Example MCC response with capabilities
    // 0x8027107e: 80, 160 and 320 allowed, 11ax/11be not disabled (B17 is
    // 11bn disabled, not counted).
    auto r=wideReport(nullptr,0,0x8027107eU);
    check(r.allow160 && r.allow320 && !r.no11ax && !r.no11be && !r.channels160 && !r.sixValid,"MCC capability bits");
    r=wideReport(nullptr,0,(1U<<8)|(1U<<13));check(!r.allow160 && !r.allow320 && r.no11ax && r.no11be,"11ax/11be disabled bits");
    uint32_t flags[110]={};
    flags[0]=ChannelValid|ChannelWidth160;           // 2.4 GHz never counts for 160
    flags[14]=ChannelValid|ChannelWidth160;flags[15]=ChannelValid|ChannelWidth160;flags[16]=ChannelWidth160; // 36, 40 valid; 44 invalid
    flags[51]=ChannelValid|ChannelActive|ChannelVlp; // 6 GHz channel 1
    flags[52]=ChannelValid|ChannelAfc;               // channel 5: passive, AFC
    flags[109]=ChannelValid;                         // channel 233
    flags[60]=ChannelActive;                         // not valid
    r=wideReport(flags,110,0);
    check(r.channels160==2 && r.sixValid==3 && r.sixActive==1 && r.sixVlp==1 && r.sixAfc==1,"5 GHz 160 and 6 GHz channel counts");
    r=wideReport(flags,51,0);check(r.channels160==2 && !r.sixValid,"a 51-entry map has no 6 GHz part");
}
// #670 HE: a synthetic 5 GHz HE AP (VHT80 on 36-48) and its elements.
constexpr uint32_t SkuHe=0x1f; // + NVM_MAC_SKU_FLAGS_802_11AX_ENABLED
static const uint8_t apMac[6]={0x01,0x00,0x89,0x12,0x04,0x10}; // HTC, ACK|BSR|link adapt, OMI+exp ext 2, BQR, UL MU dis RX
static const uint8_t apPhy[11]={0x04,0x20,0x08,0x08,0,0,0x80,0,0,0,0};    // 40/80, LDPC, STBC RX, DCM RX, PPE present
static const uint8_t apPpe[4]={0x99,0x9d,0x6a,0x60}; // 2 SS, RU242|RU484: {16,8} = {3,7},{4,2} / {5,1},{0,6}
static void heCapElem(std::vector<uint8_t> &v,const uint8_t *mac,const uint8_t *phy,uint16_t rx,uint16_t tx,bool ppe) {
    std::vector<uint8_t> e={255,0,35};e.insert(e.end(),mac,mac+6);e.insert(e.end(),phy,phy+11);
    e.push_back(rx&0xff);e.push_back(rx>>8);e.push_back(tx&0xff);e.push_back(tx>>8);
    if(phy[0]&HeWidth160In5)for(int i=0;i<2;++i){e.push_back(rx&0xff);e.push_back(rx>>8);}
    if(ppe)e.insert(e.end(),apPpe,apPpe+4);
    e[1]=static_cast<uint8_t>(e.size()-2);v.insert(v.end(),e.begin(),e.end());
}
// HE Operation: PE duration 4, TXOP RTS threshold 1023, BSS color 42, basic set.
static void heOpElem(std::vector<uint8_t> &v,uint16_t basic=0xfffc,uint8_t color=0x2a,const uint8_t *vht=nullptr) {
    std::vector<uint8_t> e={255,7,36,0xf4,static_cast<uint8_t>(0x3f|(vht?0x40:0)),0,color,static_cast<uint8_t>(basic),static_cast<uint8_t>(basic>>8)};
    if(vht){e.insert(e.end(),vht,vht+3);e[1]=10;}
    v.insert(v.end(),e.begin(),e.end());
}
static void muEdcaElem(std::vector<uint8_t> &v) {
    const uint8_t e[]={255,14,38,0x01, 0x08,0xa4,0x30, 0x27,0xa4,0x31, 0x42,0x43,0x32, 0x62,0x32,0x33};v.insert(v.end(),e,e+sizeof(e));
}
static void uoraElem(std::vector<uint8_t> &v) {const uint8_t e[]={255,2,37,0x2b};v.insert(v.end(),e,e+sizeof(e));}
static std::vector<uint8_t> heAp(bool he=true,uint16_t rx=0xfffa,uint16_t basic=0xfffc,bool vht=true) {
    std::vector<uint8_t> v;htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);
    if(vht){vhtCap(v,0x030001b0,0xfffa);vhtOp(v,1,42);}
    if(he){heCapElem(v,apMac,apPhy,rx,0xfffa,true);heOpElem(v,basic);muEdcaElem(v);uoraElem(v);}
    wmmParam(v);return v;
}
static void heCapabilities() {
    const auto o=own(3,3,SkuHe);
    check(o.ht && o.vht && o.he && !own(3,3,SkuBz).he && !own(3,3,0x13).he,"HE from the 11ax SKU bit, never without 11n");
    // iwl_iftype_cap[] station entry after iwl_nvm_fixup_sband_iftd, 5 GHz.
    const auto h5=heOwn(o,false),h2=heOwn(o,true);
    const uint8_t mac5[6]={0x01,0x78,0x20,0x8a,0xc0,0xab},phy5[11]={0x0c,0x3f,0x4e,0x09,0xfd,0x09,0x8c,0x16,0x0f,0xfc,0x01};
    check(!std::memcmp(h5.mac,mac5,6) && !std::memcmp(h5.phy,phy5,11) && h5.rx80==0xfffa && h5.tx160==0xfffa,"5 GHz sband HE capabilities, 2x2");
    check(h2.mac[3]==0x9a && h2.phy[0]==0x02 && !std::memcmp(h2.phy+1,phy5+1,10),"2.4 GHz: exponent extension 3, 40 MHz in 2.4 GHz");
    const auto h1=heOwn(own(1,1,SkuHe),false);
    check(h1.phy[2]==0x4a && h1.phy[5]==0 && h1.phy[7]==0x0e && h1.rx80==0xfffe && h1.tx80==0xfffe,"one chain: no STBC TX, Nc 1, one stream");
    // ieee80211_put_he_cap at the 80 MHz connection limit (VHT without 160).
    const uint8_t element5[28]={255,26,35, 0x01,0x78,0x20,0x8a,0xc0,0xab, 0x04,0x3f,0x4e,0x09,0xfd,0x01,0x8c,0x16,0x0f,0xfc,0x01,
        0xfa,0xff,0xfa,0xff, 0x61,0x1c,0xc7,0x71};
    auto e=heCapabilityElement(h5,80);
    check(e.length==28 && !std::memcmp(e.bytes,element5,28),"5 GHz HE element: 160 MHz, its maps and >80 MHz sounding cleared");
    e=heCapabilityElement(h2,40);check(e.length==28 && e.bytes[6]==0x9a && e.bytes[9]==0x02,"2.4 GHz HE element at the 40 MHz limit");
    e=heCapabilityElement(h2,20);check(e.length==28 && e.bytes[9]==0 && e.bytes[17]==0x0f && e.bytes[18]==0xfc,"20 MHz limit clears the width set");
    e=heCapabilityElement(h5,160);check(e.length==32 && e.bytes[9]==0x0c && e.bytes[14]==0x09,"a 160 limit would keep the 160 map");
}
static void heSelection() {
    allowAll();const auto o=own(3,3,SkuHe);
    auto c=select(36,parse(heAp()),table,o);
    check(c.he && c.mode==Mode::Vht && c.width==80 && c.center==42 && c.limit==80,"HE AP on VHT80: HE connection, 80 MHz limit");
    check(!select(36,parse(heAp()),table,o,true).he && sameChandef(select(36,parse(heAp()),table,o,true),c),"Mcc11axDisabled keeps the VHT chandef without HE");
    check(!select(36,parse(heAp()),table,own(3,3,SkuBz)).he,"no 11ax SKU, no HE");
    check(!select(36,parse(heAp(true,0xffff)),table,o).he,"AP without 1 SS HE-MCS: HE disabled");
    check(!select(36,parse(heAp(true,0xfffa,0xffc0)),table,o).he,"basic set needs 3 streams: HE disabled");
    check(!select(36,parse(heAp(true,0xfff5,0xfffa)),table,o).he,"basic 2 SS MCS 0-11 above the AP's maps: HE disabled");
    check(select(36,parse(heAp(true,0xfffa,0xfffa)),table,o).he,"basic 2 SS MCS 0-11 met by both");
    c=select(36,parse(heAp(true,0xfffa,0xfffc,false)),table,o);
    check(!c.he && c.mode==Mode::Ht && c.width==40,"5 GHz HE AP without VHT elements: HT");
    // HE Operation VHT information instead of VHT elements.
    std::vector<uint8_t> v;htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);heCapElem(v,apMac,apPhy,0xfffa,0xfffa,true);
    const uint8_t vhtInfo[3]={1,42,0};heOpElem(v,0xfffc,0x2a,vhtInfo);wmmParam(v);
    c=select(36,parse(v),table,o);check(c.he && c.mode==Mode::Vht && c.width==80,"HE Operation VHT information gives VHT80 HE");
    // Regulatory without 80 MHz: HE stays at 40 with the 40 MHz limit.
    allowAll(0);c=select(36,parse(heAp()),table,o);check(c.he && c.mode==Mode::Vht && c.width==40 && c.limit==40,"downgraded HE keeps HE at 40");
    // 2.4 GHz HE AP on HT40: HE over HT, no VHT element.
    allowAll();std::vector<uint8_t> w;htCap(w,0x19ef,0x17,0xff,0xff);htOp(w,1,5);
    const uint8_t phy2[11]={0x02,0x20,0x08,0,0,0,0x80,0,0,0,0};heCapElem(w,apMac,phy2,0xfffa,0xfffa,true);heOpElem(w);wmmParam(w);
    c=select(1,parse(w),table,o);check(c.he && c.mode==Mode::Ht && c.width==40 && c.limit==40,"2.4 GHz HE on HT40");
    RequestElements r;r.build(o,parse(w),c);
    check(r.haveHt && !r.haveVht && r.heBytes().size==28 && r.heBytes().data[9]==0x02,"2.4 GHz request: HT and HE, no VHT");
    r.build(o,parse(heAp()),select(36,parse(heAp()),table,o,true));check(!r.heBytes().data && r.haveVht,"no HE element without an HE connection");
}
static void heAssociation() {
    allowAll();const auto o=own(3,3,SkuHe);const auto ap=heAp();
    Link l;l.select(o,{ap.data(),ap.size()},36,table);l.associate(o,{ap.data(),ap.size()});
    const auto &p=l.peer;
    check(p.he && p.vht && p.rxNss==2 && p.bandwidth==80 && p.heRxMcs80==0xfffa && p.heRxMcs160==0 && p.uora,"HE peer: 2 SS, 80 MHz, zeroed 160 maps");
    wire::StationConfiguration sta={};std::memset(sta.packetExtension,7,sizeof(sta.packetExtension));stationFields(sta,p);
    check(sta.ampduSize==8 && sta.htc==0x75 && sta.ackEnabled==1 && sta.randomAllocation==1,"STA_CONFIG: exponent 6+2, HTC flags, ACK, UORA");
    const uint8_t pe[2][5][2]={{{7,3},{2,4},{7,7},{7,7},{7,7}},{{1,5},{6,0},{7,7},{7,7},{7,7}}};
    check(!std::memcmp(sta.packetExtension,pe,sizeof(pe)),"packet extension from the AP's PPE thresholds");
    auto t=rates(p,0x950,l.chandef,true,o);
    auto expect=linuxTlc(2,3,3,0,0x0b,0x950,0xfff,0xfff,3895);put32(expect.data()+20,0xff);put32(expect.data()+32,0xff);
    check(bytes(&t,sizeof(t))==expect,"HE TLC: mode HE, MCS 0-11 x2, 160 column from the zeroed map, STBC|LDPC|DCM, no SGI");
    const auto &h=l.he;
    check(h.enabled && h.color==0x2a && h.peDuration==4 && h.rtsThreshold==0x3ff && h.ecwMin==3 && h.ecwMax==5 && h.ulMuDisable==1 && h.flags==2,
          "LINK HE parameters: color, PE, RTS threshold, UORA, UL MU disable, MU EDCA flag");
    const uint16_t backoff[4][4]={{4,10,7,0x31},{4,10,8,0x30},{3,4,2,0x32},{2,3,2,0x33}};
    check(!std::memcmp(h.backoff,backoff,sizeof(backoff)),"MU EDCA records at fw AC BK,BE,VI,VO");
    // Without PPE thresholds: nominal padding 16 us.
    std::vector<uint8_t> np;htCap(np,0x09ef,0x1b,0xff,0xff);htOp(np,36,5);vhtCap(np,0x030001b0,0xfffa);vhtOp(np,1,42);
    uint8_t phyPad[11]={0x04,0x20,0x08,0x08,0,0,0,0,0,0x80,0};heCapElem(np,apMac,phyPad,0xfffa,0xfffa,false);heOpElem(np,0xfffc,0xaa);wmmParam(np);
    l.select(o,{np.data(),np.size()},36,table);l.associate(o,{np.data(),np.size()});
    std::memset(sta.packetExtension,7,sizeof(sta.packetExtension));stationFields(sta,l.peer);
    check(sta.packetExtension[0][0][0]==7 && sta.packetExtension[1][4][1]==0 && !l.peer.uora && sta.randomAllocation==0,"nominal padding 16 us: PPET16 BPSK");
    check(l.he.flags==1 && l.he.color==0x2a,"BSS color disabled flag");
    // Fallbacks: a response without HE elements and a VHT-only AP give the VHT link.
    const auto vhtOnly=heAp(false);
    Link base;base.select(own(3,3,SkuBz),{vhtOnly.data(),vhtOnly.size()},36,table);base.associate(own(3,3,SkuBz),{vhtOnly.data(),vhtOnly.size()});
    auto fields=[&](const Link &k,const Own &w){wire::StationConfiguration s={};std::memset(s.packetExtension,7,sizeof(s.packetExtension));
        stationFields(s,k.peer);auto r=rates(k.peer,0x950,k.chandef,true,w);auto b=bytes(&s,sizeof(s));auto q=bytes(&r,sizeof(r));b.insert(b.end(),q.begin(),q.end());return b;};
    Link noHe;noHe.select(o,{ap.data(),ap.size()},36,table);noHe.associate(o,{vhtOnly.data(),vhtOnly.size()});
    check(noHe.chandef.he && !noHe.peer.he && !noHe.he.enabled && fields(noHe,o)==fields(base,own(3,3,SkuBz)),"HE AP answering without HE: VHT fields");
    Link vht;vht.select(o,{vhtOnly.data(),vhtOnly.size()},36,table);vht.associate(o,{vhtOnly.data(),vhtOnly.size()});
    check(!vht.chandef.he && !vht.request.heBytes().data && fields(vht,o)==fields(base,own(3,3,SkuBz)),"VHT-only AP with the 11ax SKU: VHT fields");
}
// #669 VHT 160 MHz: our capability from the NVM channel flags, the regulatory
// NO_160MHZ map, chandef selection from the AP's VHT operation and
// capabilities (ieee80211_chandef_vht_oper), the request element, the link
// station bandwidth and TLC's 160 MHz column.
static std::vector<uint8_t> ap160(uint8_t control,uint8_t param,uint32_t info,uint8_t width,uint8_t c0,uint8_t c1,uint16_t htMode=0) {
    std::vector<uint8_t> v;htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,control,param,htMode);vhtCap(v,info,0xfffa);vhtOp(v,width,c0,c1);wmmParam(v);
    return v;
}
static void vht160() {
    constexpr uint32_t Ap160=0x0f8b69f6,Ap80=0x0f8b69b2,ApExt1=0x4f8b69b2;
    uint32_t flags[110]={};
    check(!vht160Supported(flags,110,SkuBz),"no NVM_CHANNEL_160MHZ: no VHT 160");
    flags[20]=0xe0f;check(vht160Supported(flags,110,SkuBz),"a 5 GHz channel with NVM_CHANNEL_160MHZ: VHT 160");
    check(!vht160Supported(flags,110,SkuBz&~SkuBand52),"5 GHz entries skipped without the 5.2 GHz band SKU");
    flags[20]=0;flags[60]=0x801;check(vht160Supported(flags,110,SkuBz&~SkuBand52),"a 6 GHz entry counts as in iwl_init_channel_map");
    const auto o=own(3,3,SkuBz,true),o80=own(3,3,SkuBz);
    check(o.vhtInfo==(0x039071b0U|VhtWidth160|VhtSgi160) && o80.vhtInfo==0x039071b0,"VHT 160 and SGI 160 only with vht160_supported");
    auto p=permission(36,14,0xe0f,true,RegulatoryAllow80|RegulatoryAllow160);check(p.eighty && p.oneSixty,"channel 36 allows 160");
    check(!permission(36,14,0x60f,true,RegulatoryAllow80|RegulatoryAllow160).oneSixty,"no NVM_CHANNEL_160MHZ: NO_160MHZ");
    check(!permission(36,14,0xe0f,true,RegulatoryAllow80).oneSixty,"REG_CAPA without 160 MHz: NO_160MHZ");
    check(!permission(6,5,0xe0f,true,RegulatoryAllow80|RegulatoryAllow160).oneSixty,"no 160 MHz on 2.4 GHz");
    allowAll(RegulatoryAllow80|RegulatoryAllow160);
    auto pick=[&](unsigned control,const std::vector<uint8_t> &v,const Own &own){return select(control,parse(v),table,own);};
    // VHT80 operation with CCFS1 8 channels from CCFS0 (802.11-2020 Table 9-274), 160 MHz AP.
    auto c=pick(36,ap160(36,5,Ap160,1,42,50),o);
    check(c.mode==Mode::Vht && c.width==160 && c.center==50 && c.limit==160 && c.phyWidth()==3,"160 MHz AP on an allowed block: VHT160");
    check(c.controlPosition()==3,"control 36 is 70 MHz below center 50: ctrl_pos 3");
    c=pick(64,ap160(64,7,Ap160,1,58,50),o);check(c.width==160 && c.center==50 && c.controlPosition()==7,"control 64: 70 MHz above, ctrl_pos 7");
    c=pick(52,ap160(52,5,Ap160,1,58,50),o);check(c.width==160 && c.controlPosition()==4,"control 52: 10 MHz above, ctrl_pos 4");
    c=pick(100,ap160(100,5,Ap160,1,106,114),o);check(c.width==160 && c.center==114,"160 MHz on the 100-128 block");
    c=pick(36,ap160(36,5,Ap80,2,50,0),o);check(c.width==160 && c.center==50,"deprecated 160 MHz encoding");
    c=pick(36,ap160(36,5,ApExt1,1,42,0,50U<<5),o);check(c.width==160 && c.center==50,"Extended NSS BW 1: second center from HT CCFS2");
    c=pick(36,ap160(36,5,ApExt1,1,42,50),o);check(c.width==80,"Extended NSS BW 1 ignores CCFS1 when CCFS2 is zero");
    c=pick(36,ap160(36,5,Ap80,1,42,50),o);check(c.width==80 && c.center==42,"AP without 160 capability: CCFS1 ignored, VHT80");
    c=pick(36,ap160(36,5,Ap160,1,42,58),o);check(c.width==80 && c.center==42,"80+80 (CCFS1 16 channels away) is never ours: VHT80");
    c=pick(44,ap160(44,7,Ap160,1,42,50),o);check(c.mode==Mode::Ht,"VHT160 whose primary 40 differs from HT40: HT kept");
    // AP offering only 80: VHT80, limit still 160 (mac80211 keeps bw_limit), 160 advertised.
    c=pick(36,ap160(36,5,Ap160,1,42,0),o);check(c.mode==Mode::Vht && c.width==80 && c.center==42 && c.limit==160,"AP operating at 80 MHz: VHT80");
    uint8_t e[14];vhtCapabilityElement(e,o,parse(ap160(36,5,Ap160,1,42,0)).vhtCap,c.limit);
    check(u32(e+2)==o.vhtInfo,"limit 160: VHT element carries 160 MHz and SGI 160");
    // Our capability or the regulatory map without 160.
    c=pick(36,ap160(36,5,Ap160,1,42,50),o80);check(c.width==80 && c.center==42 && c.limit==80,"no VHT 160 capability: VHT80");
    vhtCapabilityElement(e,o,parse(ap160(36,5,Ap160,1,42,50)).vhtCap,80);
    check(u32(e+2)==(o.vhtInfo&~(VhtWidthMask|VhtSgi160)),"limit 80: no 160 MHz in the VHT element");
    table[60].oneSixty=false;
    c=pick(36,ap160(36,5,Ap160,1,42,50),o);check(c.mode==Mode::Vht && c.width==80 && c.center==42 && c.limit==80,"NO_160MHZ on subchannel 60: primary 80");
    c=pick(52,ap160(52,5,Ap160,1,58,50),o);check(c.width==80 && c.center==58,"NO_160MHZ: the upper primary 80 for control 52");
    allowAll(RegulatoryAllow80);
    c=pick(36,ap160(36,5,Ap160,1,42,50),o);check(c.width==80 && c.limit==80,"REG_CAPA without 160 MHz: VHT80");
    // Link station and TLC (vht.c, sta_info.c, mld/tlc.c).
    allowAll(RegulatoryAllow80|RegulatoryAllow160);
    auto link=[&](const std::vector<uint8_t> &v,unsigned control){Link l;l.select(o,{v.data(),v.size()},control,table);l.associate(o,{v.data(),v.size()});return l;};
    auto l=link(ap160(36,5,Ap160,1,42,50),36);
    check(l.peer.bandwidth==160 && (l.peer.vhtInfo&VhtWidthMask)==VhtWidth160 && (l.peer.vhtInfo&VhtSgi160) && l.peer.vhtTxMcs==0xfffa,"160 MHz link station");
    auto t=rates(l.peer,0x950,l.chandef,true,o);
    check(t.width==3 && t.mode==2 && t.sgi==(1|2|4|8) && t.htRates[0][0]==0x3ff && t.htRates[0][1]==0x3ff && t.htRates[1][0]==0x3ff && t.htRates[1][1]==0x3ff,
          "TLC: 160 MHz, SGI 20/40/80/160, MCS 0-9 x2 at <=80 and 160");
    check(rates(l.peer,0x950,l.chandef,false,o).width==0,"160 MHz TLC is 20 MHz until authorized");
    l=link(ap160(36,5,Ap80,2,50,0),36);
    t=rates(l.peer,0x950,l.chandef,true,o);
    check(l.chandef.width==160 && l.peer.bandwidth==80 && !(l.peer.vhtInfo&VhtSgi160) && t.width==2 && t.sgi==(1|2|4) && !t.htRates[0][1],"160 MHz BSS, AP station without 160: TLC 80");
    l=link(ap160(36,5,ApExt1,1,42,0,50U<<5),36);
    t=rates(l.peer,0x950,l.chandef,true,o);
    check(l.peer.bandwidth==160 && t.width==3 && t.htRates[0][0]==0x3ff && !t.htRates[0][1] && !t.htRates[1][1],"Extended NSS BW 1: half the streams at 160, no 160 column");
    l=link(ap160(36,5,Ap160,1,42,0),36);
    t=rates(l.peer,0x950,l.chandef,true,o);check(l.chandef.width==80 && l.peer.bandwidth==160 && t.width==2 && !t.htRates[0][1],"80 MHz BSS: TLC 80");
    // rate_n_flags VHT (3<<8) 160 MHz (3<<11), NSS2, MCS 9: 468 data subcarriers.
    auto r=rateInfo(0x0300|0x1800|0x20|9);check(r.width==160 && r.kbps==1560000,"VHT160 MCS9 NSS2 LGI 1560 Mbps");
    r=rateInfo(0x0300|0x1800|0x20|9|(1U<<20));check(r.kbps==1733333,"VHT160 MCS9 NSS2 SGI 1733.3 Mbps");
}


// #671 EHT. AP elements: HE phy0 0x0c (40/80 and 160) with 160 maps, an EHT
// capability (MAC B1.0 A-MPDU exponent extension, PHY B5 PPE present and
// extra LTF) with <=80 and 160 triples, then PPE thresholds for 2 SS and
// RU 242/484: {high, low} = {1,2},{3,4} / {5,6},{0,1}.
static const uint8_t ehtPpe[5]={0x31,0xa2,0xb1,0x46,0x00};
static void ehtCapElem(std::vector<uint8_t> &v,uint8_t phy0,unsigned triples,uint8_t nss=0x22,bool ppe=true,uint8_t mac0=0) {
    std::vector<uint8_t> e={255,0,108,mac0,0x01,phy0,0,0,0,0,static_cast<uint8_t>(0x40|(ppe?0x08:0)),0,0,0};
    for(unsigned i=0;i<3*triples;++i)e.push_back(nss);
    if(ppe)e.insert(e.end(),ehtPpe,ehtPpe+5);
    e[1]=static_cast<uint8_t>(e.size()-2);v.insert(v.end(),e.begin(),e.end());
}
// EHT Operation: parameters, basic set, optional {control, CCFS0, CCFS1} and bitmap.
static void ehtOpElem(std::vector<uint8_t> &v,int width=-1,uint8_t c0=0,uint8_t c1=0,int bitmap=-1,uint8_t basic=0x11) {
    std::vector<uint8_t> e={255,0,106,0,basic,basic,basic,basic};
    if(width>=0){e[3]|=1;e.push_back(static_cast<uint8_t>(width));e.push_back(c0);e.push_back(c1);}
    if(width>=0 && bitmap>=0){e[3]|=2;e.push_back(static_cast<uint8_t>(bitmap));e.push_back(static_cast<uint8_t>(bitmap>>8));}
    e[1]=static_cast<uint8_t>(e.size()-2);v.insert(v.end(),e.begin(),e.end());
}
static const uint8_t apPhy160[11]={0x0c,0x20,0x08,0x08,0,0,0x80,0,0,0,0};
static std::vector<uint8_t> ehtAp(int width=-1,uint8_t c0=0,uint8_t c1=0,int bitmap=-1,uint8_t basic=0x11,bool eht=true) {
    std::vector<uint8_t> v;htCap(v,0x09ef,0x1b,0xff,0xff);htOp(v,36,5);vhtCap(v,0x030001b0,0xfffa);vhtOp(v,1,42);
    heCapElem(v,apMac,apPhy160,0xfffa,0xfffa,true);heOpElem(v);muEdcaElem(v);uoraElem(v);
    if(eht){ehtCapElem(v,0,2);ehtOpElem(v,width,c0,c1,bitmap,basic);}
    wmmParam(v);return v;
}
static void ehtElements() {
    auto e=parse(ehtAp(3,42,50,0x80));
    check(e.ehtCap.present && e.ehtCap.mcsLength==6 && e.ehtCap.mcs[5]==0x22 && e.ehtCap.ppeLength==5 && e.ehtCap.ppe[2]==0xb1 &&
          e.ehtCap.mac[1]==1 && e.ehtCap.phy[5]==0x48,"EHT capabilities: HE 160 selects two MCS triples, then 5 PPE octets");
    check(e.ehtOp.present && e.ehtOp.info && e.ehtOp.width==3 && e.ehtOp.center1==50 && e.ehtOp.punctured==0x80 &&
          e.ehtOp.basic[3]==0x11,"EHT operation with information and the disabled subchannel bitmap");
    // Without HE Capabilities the EHT element is not parsed (parse.c).
    std::vector<uint8_t> w;ehtCapElem(w,0,2);check(!parse(w).ehtCap.present,"EHT capabilities need HE capabilities first");
    // One MCS triple short of what HE 160 needs, and a bitmap flag without its octets.
    w.clear();heCapElem(w,apMac,apPhy160,0xfffa,0xfffa,true);ehtCapElem(w,0,1,0x22,false);
    const uint8_t shortOp[]={255,9,106, 0x03, 0x11,0x11,0x11,0x11, 3,42,50};w.insert(w.end(),shortOp,shortOp+sizeof(shortOp));
    e=parse(w);check(!e.ehtCap.present && !e.ehtOp.present,"undersized EHT elements ignored");
}
static void ehtCapabilities() {
    const auto o=own(3,3,SkuHe);check(o.eht && !own(3,3,SkuBz).eht,"EHT with HE (FM eht_supported)");
    const auto e5=ehtOwn(o,Band::Ghz5),e6=ehtOwn(o,Band::Ghz6);
    const uint8_t phy5[9]={0xcc,0x1f,0x49,0x20,0x18,0x66,0,0,0x03};
    check(e5.mac[0]==0x02 && !std::memcmp(e5.phy,phy5,9) && e5.mcs[0]==0x22 && e5.mcs[8]==0x22,"5 GHz EHT capabilities, 2x2");
    check(e6.phy[0]==0xce && e6.phy[1]==0xff && !std::memcmp(e6.phy+2,phy5+2,7),"6 GHz: 320 MHz and its beamformee SS");
    check(heOwn(o,Band::Ghz6).mac[3]==0x92 && heOwn(o,Band::Ghz5).mac[3]==0x8a,"6 GHz HE A-MPDU exponent extension 2 with EHT");
    const auto e1=ehtOwn(own(1,1,SkuHe),Band::Ghz5);check(e1.phy[2]==0 && e1.phy[4]==0x08 && e1.mcs[3]==0x11,"one chain: one stream");
    auto u=o;u.ehtStepUrm=true;auto eu=ehtOwn(u,Band::Ghz6);check(eu.mcs[6]==0x22 && !eu.mcs[7] && !eu.mcs[8],"step_urm: 320 MHz MCS 0-9 only");
    u=o;u.ehtReduced=true;eu=ehtOwn(u,Band::Ghz6);
    check(!(eu.phy[0]&EhtWidth320In6) && !eu.mcs[6] && !eu.mcs[2] && !eu.mcs[5] && eu.phy[8]==0x01,"reduced SKU: no 320 MHz or 4096-QAM");
    // ieee80211_put_eht_cap per connection limit.
    const uint8_t at80[17]={255,15,108,0x02,0, 0xcc,0x03,0x01,0x20,0x18,0x66,0,0,0x03, 0x22,0x22,0x22};
    auto el=ehtCapabilityElement(o,Band::Ghz5,80);check(el.length==17 && !std::memcmp(el.bytes,at80,17),"5 GHz EHT element at 80 MHz");
    el=ehtCapabilityElement(o,Band::Ghz5,160);check(el.length==20 && el.bytes[1]==18 && el.bytes[6]==0x1f && el.bytes[7]==0x09,"160 MHz keeps the 160 triple");
    el=ehtCapabilityElement(o,Band::Ghz6,320);check(el.length==23 && el.bytes[5]==0xce && el.bytes[6]==0xff && el.bytes[7]==0x49,"6 GHz 320 MHz element");
    el=ehtCapabilityElement(o,Band::Ghz6,160);check(el.length==20 && el.bytes[5]==0xcc && el.bytes[6]==0x1f,"6 GHz below 320 drops 320");
    el=ehtCapabilityElement(o,Band::Ghz24,40);check(el.length==17 && el.bytes[5]==0xcc,"2.4 GHz at 40 MHz: one triple");
    el=ehtCapabilityElement(o,Band::Ghz24,20);
    check(el.length==18 && el.bytes[5]==0xc8 && el.bytes[14]==0x22 && el.bytes[17]==0x22,"20 MHz: 242-tone RU cleared, 20 MHz-only form");
}
static void ehtSelection() {
    allowAll();const auto o=own(3,3,SkuHe);
    auto c=select(36,parse(ehtAp()),table,o);
    check(c.eht && c.he && c.width==80 && c.center==42 && c.limit==80 && !c.punctured,"EHT AP without operation information: EHT80");
    RequestElements r;r.build(o,parse(ehtAp()),c);check(r.ehtBytes().size==17 && r.heBytes().size==28,"request carries HE and EHT");
    check(!select(36,parse(ehtAp(-1,0,0,-1,0x11,false)),table,o).eht,"HE-only AP: HE");
    Policy p;p.no11be=true;c=select(36,parse(ehtAp()),table,o,p);check(!c.eht && c.he && c.width==80,"Mcc11beDisabled: HE");
    check(!select(36,parse(ehtAp(-1,0,0,-1,0x13)),table,o).eht,"basic EHT set needs 3 streams: HE");
    // A 160 MHz EHT operation around the VHT80 primary, with our VHT 160.
    allowAll(RegulatoryAllow80|RegulatoryAllow160);const auto o160=own(3,3,SkuHe,true);
    c=select(36,parse(ehtAp(3,42,50)),table,o160);check(c.eht && c.width==160 && c.center==50 && c.limit==160,"EHT operation widens VHT80 to 160");
    c=select(36,parse(ehtAp(3,42,50,0x80)),table,o160);check(c.eht && c.width==160 && c.punctured==0x80,"channel 64 punctured");
    table[64].enabled=false;c=select(36,parse(ehtAp(3,42,50,0x80)),table,o160);check(c.width==160 && c.punctured==0x80,"a punctured subchannel need not be usable");
    p=Policy();p.puncturing=false;c=select(36,parse(ehtAp(3,42,50,0x80)),table,o160,p);
    check(c.eht && c.width==80 && c.center==42 && !c.punctured && c.limit==80,"puncturing disallowed: primary 80 without the hole");
    allowAll(RegulatoryAllow80|RegulatoryAllow160);
    c=select(36,parse(ehtAp(3,42,50,0x01)),table,o160);check(!c.eht && c.he && c.width==80,"punctured primary: invalid, HE");
    c=select(36,parse(ehtAp(3,42,50,0x50)),table,o160);check(!c.eht && c.he,"pattern not in the 160 MHz list: HE");
    c=select(36,parse(ehtAp(3,58,50)),table,o160);check(c.eht && c.width==160,"CCFS1 is the 160 MHz center");
    c=select(36,parse(ehtAp(3,42,114)),table,o160);check(!c.eht && c.width==80,"control outside the EHT block: HE");
    // 320 MHz exists only on 6 GHz: downgraded to the usable 160.
    c=select(36,parse(ehtAp(4,0,66)),table,o160);check(c.eht && c.width==160 && c.center==50,"5 GHz 320 MHz operation: 160");
    // Regulatory without 80 MHz on 5 GHz: the 40 MHz limit leaves EHT.
    allowAll(0);c=select(36,parse(ehtAp()),table,o);check(!c.eht && c.he && c.width==40,"EHT not at 40 MHz on 5 GHz");
    // 2.4 GHz EHT on HT40.
    allowAll();std::vector<uint8_t> w;htCap(w,0x19ef,0x17,0xff,0xff);htOp(w,1,5);
    const uint8_t phy2[11]={0x02,0x20,0x08,0,0,0,0x80,0,0,0,0};heCapElem(w,apMac,phy2,0xfffa,0xfffa,true);heOpElem(w);
    ehtCapElem(w,0,1);ehtOpElem(w);wmmParam(w);
    c=select(1,parse(w),table,o);check(c.eht && c.band==Band::Ghz24 && c.width==40 && c.limit==40,"2.4 GHz EHT on HT40");
    r.build(o,parse(w),c);check(r.ehtBytes().size==17,"2.4 GHz EHT element");
}
static void ehtGeometry() {
    Chandef c;c.band=Band::Ghz6;c.control=5;c.center=31;c.width=320;
    check(valid(c) && c.phyWidth()==4,"6 GHz 320-1 around channel 31");
    c.center=63;c.control=37;check(valid(c),"320-2 around channel 63");
    c.center=47;check(!valid(c),"320 MHz center off the 160 MHz step");
    c.control=5;c.center=31;const auto p=primary(c,80);check(p.center==7 && p.width==80,"primary 80 of 320");
    c.punctured=0xc000;check(valid(c),"320 MHz pattern 0xc000");
    c.punctured=0x0003;check(!valid(c),"punctured primary 20 at 320");
    Chandef d=c;d.punctured=0x0c00;const auto down=downgrade(d);check(down.width==160 && down.center==15 && !down.punctured,"320 -> 160 drops the far half");
    d.control=37;d.punctured=0x0c00;const auto up=downgrade(d);check(up.center==47 && up.punctured==0x0c,"upper primary 160 keeps its holes");
    d=Chandef();d.band=Band::Ghz6;d.control=1;d.center=15;d.width=160;d.punctured=0x0002;check(valid(d),"160 MHz hole next to the primary");
    d=downgrade(d);check(d.width==80 && d.punctured==0x2,"80 MHz keeps it");
    d=downgrade(d);check(d.width==20 && !d.punctured && d.center==1,"a hole in the primary 40 downgrades again to 20");
}
static void ehtAssociation() {
    allowAll(RegulatoryAllow80|RegulatoryAllow160);const auto o=own(3,3,SkuHe,true);
    Link l;const auto ap=ehtAp(3,42,50);l.select(o,{ap.data(),ap.size()},36,table);l.associate(o,{ap.data(),ap.size()});
    check(l.peer.eht && l.peer.ehtMcs[3]==0x22 && l.peer.bandwidth==160 && l.peer.rxNss==2,"EHT link station from the response");
    wire::StationConfiguration s={};stationFields(s,l.peer);
    // A-MPDU: VHT exponent 6 + HE extension 2 (apMac[3] 0x12) + EHT 1 = 9.
    check(s.ampduSize==9,"EHT A-MPDU exponent extension adds on");
    const uint8_t want[2][5][2]={{{2,1},{4,3},{4,3},{4,3},{4,3}},{{6,5},{1,0},{1,0},{1,0},{1,0}}};
    check(!std::memcmp(s.packetExtension,want,sizeof(want)),"EHT PPE thresholds with inheritance");
    auto t=rates(l.peer,0x15,l.chandef,false,o);
    check(t.mode==4 && t.width==0 && t.htRates[0][0]==0x3fff && t.htRates[1][0]==0x3fff && !t.htRates[0][1] && (t.flags&0x40),
          "TLC EHT before authorization: <=80 column only, extra LTF");
    t=rates(l.peer,0x15,l.chandef,true,o);check(t.width==3 && t.htRates[0][1]==0x3fff && t.htRates[1][1]==0x3fff && !t.htRates[0][2],"authorized at 160: the 160 column");
    // A 1 SS EHT AP: no second stream.
    std::vector<uint8_t> one;htCap(one,0x09ef,0x1b,0xff,0);htOp(one,36,5);vhtCap(one,0x030001b0,0xfffe);vhtOp(one,1,42);
    heCapElem(one,apMac,apPhy160,0xfffe,0xfffe,true);heOpElem(one);ehtCapElem(one,0,2,0x11);ehtOpElem(one);wmmParam(one);
    l.select(o,{one.data(),one.size()},36,table);l.associate(o,{one.data(),one.size()});
    t=rates(l.peer,0x15,l.chandef,true,o);check(l.peer.rxNss==1 && t.htRates[0][0]==0x3fff && !t.htRates[1][0],"1 SS EHT peer");
    // A response without EHT on an EHT connection: HE link station.
    const auto heOnly=ehtAp(3,42,50,-1,0x11,false);l.select(o,{ap.data(),ap.size()},36,table);l.associate(o,{heOnly.data(),heOnly.size()});
    check(!l.peer.eht && l.peer.he && rates(l.peer,0x15,l.chandef,true,o).mode==3,"response without EHT: HE rates");
    // Regulatory puncturing answer.
    Regulatory g;check(g.puncturing(),"no map: puncturing allowed");
    g.apply(nullptr,0,RegulatoryPuncturing,0x434e,10);check(g.puncturing(),"v10 B18: allowed");
    g.apply(nullptr,0,0,0x434e,10);check(!g.puncturing(),"v10 without B18: disallowed");
    g.apply(nullptr,0,0,0x5553,8);check(!g.puncturing(),"v8 US: disallowed without BIOS");
    g.apply(nullptr,0,0,0x434e,8);check(g.puncturing(),"v8 CN: allowed");
}

// #673 a 6 GHz HE AP on channel 37: HE Operation with 6 GHz Operation
// Information {primary, control, CCFS0, CCFS1, minimum rate} and the HE 6
// GHz Band Capabilities; optional EHT.
static Permission six[234];
static void openSix(bool threeTwenty=true) {
    for(auto &p:six)p=Permission();
    for(unsigned n=1;n<=233;n+=4){six[n].enabled=six[n].eighty=six[n].oneSixty=true;six[n].threeTwenty=threeTwenty;}
}
static std::vector<uint8_t> sixAp(uint8_t width,uint8_t c0,uint8_t c1,uint8_t primary=37,bool sixCap=true,int ehtWidth=-2,
                                  uint8_t ehtC0=0,uint8_t ehtC1=0,uint8_t control=0) {
    std::vector<uint8_t> v;
    heCapElem(v,apMac,apPhy160,0xfffa,0xfffa,true);
    const uint8_t op[]={255,12,36,0xf4,0x3f,0x02,0x2a,0xfc,0xff,primary,static_cast<uint8_t>(width|control),c0,c1,6};
    v.insert(v.end(),op,op+sizeof(op));
    if(sixCap){const uint8_t e[]={255,3,59,0xbd,0x36};v.insert(v.end(),e,e+sizeof(e));} // density 5, exp 7, MPDU 11454, SMPS off
    if(ehtWidth>-2){ehtCapElem(v,EhtWidth320In6,3);ehtOpElem(v,ehtWidth,ehtC0,ehtC1);}
    wmmParam(v);return v;
}
static void sixGhzAssociation() {
    openSix();const auto o=own(3,3,SkuHe),o160=own(3,3,SkuHe,true);
    Policy p;p.sixGhz=true;p.six=six;
    auto c=select(37,parse(sixAp(2,39,0)),table,o,p);
    check(c.he && !c.eht && c.band==Band::Ghz6 && c.width==80 && c.center==39 && c.limit==160,"6 GHz HE80 from the 6 GHz operation, our HE 160 limit");
    c=select(37,parse(sixAp(3,39,47)),table,o160,p);check(c.he && c.width==160 && c.center==47 && c.limit==160,"6 GHz HE160 (CCFS1 eight from CCFS0)");
    six[61].oneSixty=false;c=select(37,parse(sixAp(3,39,47)),table,o,p);check(c.he && c.width==80 && c.center==39 && c.limit==80,"no 160 MHz permission on 61: the primary 80");openSix();
    c=select(37,parse(sixAp(3,39,71)),table,o160,p);check(c.he && c.width==80 && c.center==39,"80+80 keeps its first 80");
    c=select(37,parse(sixAp(1,35,0)),table,o,p);check(c.he && c.width==40 && c.center==35,"6 GHz HE40");
    c=select(37,parse(sixAp(2,39,0,37,true,4,0,63)),table,o160,p);
    check(c.he && c.eht && c.width==320 && c.center==63 && c.limit==320,"6 GHz EHT320 from the EHT operation");
    openSix(false);c=select(37,parse(sixAp(2,39,0,37,true,4,0,63)),table,o160,p);
    check(c.eht && c.width==160 && c.center==47 && c.limit==160,"no 320 MHz permission: primary 160");
    openSix();c=select(37,parse(sixAp(2,39,0,37,true,-1)),table,o160,p);check(c.eht && c.width==80 && c.center==39,"EHT without operation information: the HE 6 GHz chandef");
    // Refusals (mlme.c: non-HE 6 GHz connections are rejected).
    check(!select(37,parse(sixAp(2,39,0,37,false)),table,o,p).he,"no HE 6 GHz Band Capabilities: refused");
    check(!select(37,parse(sixAp(2,39,0,41)),table,o,p).he,"6 GHz primary other than the scanned channel: refused");
    check(!select(37,parse(sixAp(2,39,0)),table,own(3,3,SkuBz),p).he,"no 11ax SKU: refused");
    check(!select(37,parse(sixAp(2,43,0)),table,o,p).he,"control outside the 80 MHz block: refused");
    six[37].enabled=false;check(!select(37,parse(sixAp(2,39,0)),table,o,p).he,"closed control channel: refused");
    openSix();six[45].eighty=false;c=select(37,parse(sixAp(2,39,0)),table,o,p);check(c.he && c.width==40 && c.center==35,"no 80 MHz on 45: HE40");
    openSix();Policy no=p;no.no11ax=true;check(!select(37,parse(sixAp(2,39,0)),table,o,no).he,"Mcc11axDisabled: refused");
    Link l;auto ap=sixAp(2,39,0,37,false);l.select(o,{ap.data(),ap.size()},37,table,p);check(l.refused(),"Link refuses a non-HE 6 GHz chandef");
    // Association request: no HT/VHT, HE then HE 6 GHz then the regulatory connectivity element.
    ap=sixAp(2,39,0);p.sixAvailable=true;l.select(o,{ap.data(),ap.size()},37,table,p);
    check(!l.refused() && !l.request.htBytes().data && !l.request.vhtBytes().data && l.request.heBytes().size,"6 GHz request: HE without HT/VHT");
    const auto sb=l.request.sixBytes();
    check(sb.size==5 && sb.data[2]==59 && (sb.data[3]|sb.data[4]<<8)==heSixCapability(o) && ((heSixCapability(o)>>9)&3)==3,"HE 6 GHz Band Capabilities, SMPS disabled");
    auto rc=l.request.regConnBytes();check(rc.size==4 && rc.data[2]==137 && rc.data[3]==0x07,"regulatory connectivity without AFC: LPI valid/set, SP valid");
    p.sixAfc=true;l.select(o,{ap.data(),ap.size()},37,table,p);rc=l.request.regConnBytes();check(rc.data && rc.data[3]==0x0f,"with AFC: SP set");
    Policy closed;RequestElements r;r.build(o,parse(heAp()),select(36,parse(heAp()),table,o),closed);
    check(!r.regConnBytes().data && !r.sixBytes().data,"6 GHz closed: no regulatory connectivity element");
    check(l.phy(37,Band::Ghz6).width==80 && l.phy(37,Band::Ghz5).width==20,"phy() matches the band too");
    // Peer: HE alone, A-MPDU and MPDU length from the HE 6 GHz capabilities.
    l.associate(o,{ap.data(),ap.size()});
    check(l.peer.he && !l.peer.ht && !l.peer.vht && l.peer.six && l.peer.maxAmsdu==11454 && l.peer.aggregation(),"6 GHz peer: HE, 11454");
    wire::StationConfiguration cmd={};stationFields(cmd,l.peer);
    check(cmd.ampduSpacing==5 && cmd.ampduSize==9,"density 5, exponent 7 from the HE 6 GHz capabilities plus the HE extension 2");
    const auto t=rates(l.peer,0xff0,l.chandef,true,o);check(t.mode==3 && t.maxMpdu==11454 && t.width==2,"TLC: HE, 80 MHz, 11454");
    allowAll();
}
int main() {
    elements();capabilities();permissions();widths();requestElements();negotiation();effectiveElements();linkFields();rates();linkState();wideElements();wideRegulatory();heCapabilities();heSelection();heAssociation();vht160();
    ehtElements();ehtCapabilities();ehtSelection();ehtGeometry();ehtAssociation();sixGhzAssociation();
    std::printf("PASS NegotiationTests checks=%u\n",checks);
}
