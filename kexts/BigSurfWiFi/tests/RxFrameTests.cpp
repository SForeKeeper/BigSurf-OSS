// SPDX-License-Identifier: BSD-3-Clause
// REPLY_RX_MPDU_CMD normalization against an independent model of Linux
// iwl_mld_rx_mpdu / iwl_mld_rx_crypto / iwl_mld_build_rx_skb (mld/rx.c:
// 1544-1626, 1907-1959, 2020-2165) with fw/api/rx.h descriptor offsets
// (mpdu_len 0, mac_flags1 2, mac_flags2 3 (PAD 0x20), amsdu_info 4, status 12,
// reorder_data 16, rate_n_flags 36). The alignment pad follows the MAC header
// and the security header; normalized frames then pass the production data
// and EAPOL receive paths.
#include "RxFrame.hpp"
#include "SupplicantData.hpp"
#include "SupplicantEapol.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static Error accept(void *,const wire::SecurityKey &){return Error::None;}
using V=std::vector<uint8_t>;
static const uint8_t own[6]={2,0x11,0x22,0x33,0x44,0x55},ap[6]={2,0xaa,0xbb,0xcc,0xdd,0xee},server[6]={2,0x99,0x88,0x77,0x66,0x55};
// 802.11 header from the AP (FromDS): A1 us, A2 AP, A3 source.
static V header(uint8_t fc0,uint8_t fc1,uint16_t seq,int tid) {
    V h(24,0);h[0]=fc0;h[1]=fc1;std::memcpy(h.data()+4,own,6);std::memcpy(h.data()+10,ap,6);std::memcpy(h.data()+16,server,6);
    put16(h.data()+22,static_cast<uint16_t>(seq<<4));
    if(tid>=0){h.push_back(static_cast<uint8_t>(tid));h.push_back(0);}
    return h;
}
static V descriptor(const V &mpdu,uint32_t status,bool pad,uint8_t flags1=0) {
    V d(64,0);put16(d.data(),static_cast<uint16_t>(mpdu.size()));d[2]=flags1;d[3]=pad?0x20:0;put32(d.data()+12,status);
    put32(d.data()+36,0x0103);d.insert(d.end(),mpdu.begin(),mpdu.end());return d;
}
static const V ccmpHeader(uint64_t pn) {
    V iv(8,0);iv[0]=static_cast<uint8_t>(pn);iv[1]=static_cast<uint8_t>(pn>>8);iv[3]=0x20;
    for(int i=0;i<4;++i)iv[4+i]=static_cast<uint8_t>(pn>>(16+8*i));return iv;
}
// DHCP-like IPv4 payload after LLC/SNAP.
static const V body={0xaa,0xaa,3,0,0,0,8,0,0x45,0,0,0x1c,0,0,0x40,0};

int main() {
    // mac80211 ieee80211_hdrlen.
    uint8_t f[2]={0x08,0x02};check(macHeaderLength(f)==24,"data 24");
    f[0]=0x88;check(macHeaderLength(f)==26,"QoS data 26");
    f[1]=0x03;check(macHeaderLength(f)==32,"QoS four-address 32");
    f[0]=0x08;check(macHeaderLength(f)==30,"four-address 30");
    f[0]=0x88;f[1]=0x82;check(macHeaderLength(f)==30,"QoS + HT Control 30");
    f[0]=0xd0;f[1]=0;check(macHeaderLength(f)==24,"management 24");
    f[1]=0x80;check(macHeaderLength(f)==28,"management + HT Control 28");
    f[0]=0xd4;check(!macHeaderLength(f),"control frames have no header length here");
    // iwl_mld_rx_crypto security header lengths.
    const uint8_t prot[2]={0x88,0x42},plain[2]={0x88,0x02};
    check(rxCryptLength(prot,0x243)==8 && rxCryptLength(prot,0x543)==8 && rxCryptLength(prot,0x363)==8,"CCM/GCM/TKIP 8");
    check(!rxCryptLength(prot,0x103) && !rxCryptLength(prot,0x003) && !rxCryptLength(plain,0x243),"WEP/none/unprotected 0");

    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};SupplicantSecurity security;security.associate(ap,true);
    const uint8_t tk[16]={7};
    check(keys.install(0,false,tk,16,0,0,nullptr,accept)==Error::None && keys.install(1,true,tk,16,0,0,nullptr,accept)==Error::None &&
          security.port(1,keys)==Error::None,"authorized RSN port");
    SupplicantData data;uint8_t out[4096],ethernet[4096];RxMpdu m;

    // kit101: CCMP QoS Data TID 0 with the device pad: header 26 | IV 8 | pad 2 | body.
    V mpdu=header(0x88,0x42,0x10,0);V iv=ccmpHeader(1);mpdu.insert(mpdu.end(),iv.begin(),iv.end());
    mpdu.push_back(0xee);mpdu.push_back(0xee);mpdu.insert(mpdu.end(),body.begin(),body.end());
    V packet=descriptor(mpdu,0x243,true);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok && m.header==26 && m.crypt==8 && m.pad==2 && m.length==50,
          "padded CCMP QoS layout");
    V expected=header(0x88,0x42,0x10,0);expected.insert(expected.end(),iv.begin(),iv.end());expected.insert(expected.end(),body.begin(),body.end());
    check(V(out,out+m.length)==expected,"pad removed after the IV, IV intact");
    check(m.status==0x243 && m.rate==0x0103 && m.macFlags2==0x20,"descriptor fields");
    auto n=data.receive({out,m.length},m.status,own,ap,security,keys,ethernet,sizeof(ethernet));
    check(n==22 && !std::memcmp(ethernet,own,6) && !std::memcmp(ethernet+6,server,6) && ethernet[12]==8 && ethernet[14]==0x45,
          "padded QoS Data reaches Ethernet");
    // Negative control: the pre-fix normalization (pad skipped straight after
    // the 26-byte header) corrupts the CCMP header and the frame is refused.
    V old(packet.begin()+64,packet.begin()+64+26);old.insert(old.end(),packet.begin()+64+28,packet.end());
    iv=ccmpHeader(2);std::memcpy(mpdu.data()+26,iv.data(),8);packet=descriptor(mpdu,0x243,true);
    old.assign(packet.begin()+64,packet.begin()+64+26);old.insert(old.end(),packet.begin()+64+28,packet.end());
    check(!data.receive({old.data(),old.size()},0x243,own,ap,security,keys,ethernet,sizeof(ethernet)) &&
          data.lastDrop==SupplicantData::Drop::Crypto,"the kit100/kit101 layout drops every CCMP QoS frame (Crypto)");
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok &&
          data.receive({out,m.length},m.status,own,ap,security,keys,ethernet,sizeof(ethernet))==22,"PN 2 not consumed by the refused frame");

    // Unpadded descriptor of the same frame (device alignment off).
    mpdu=header(0x88,0x42,0x11,0);iv=ccmpHeader(3);mpdu.insert(mpdu.end(),iv.begin(),iv.end());mpdu.insert(mpdu.end(),body.begin(),body.end());
    packet=descriptor(mpdu,0x243,false);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok && !m.pad && m.length==50 &&
          data.receive({out,m.length},m.status,own,ap,security,keys,ethernet,sizeof(ethernet))==22,"unpadded CCMP QoS Data");
    // kit097 shape: non-QoS 24-byte header never has a pad.
    mpdu=header(0x08,0x42,0x12,-1);iv=ccmpHeader(4);mpdu.insert(mpdu.end(),iv.begin(),iv.end());mpdu.insert(mpdu.end(),body.begin(),body.end());
    packet=descriptor(mpdu,0x243,false);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok && m.header==24 && m.length==48 &&
          data.receive({out,m.length},m.status,own,ap,security,keys,ethernet,sizeof(ethernet))==22,"non-QoS CCMP Data");
    // Trailing MIC/CRC left by the device (mac_flags1 MIC_CRC_LEN 4 -> 8 bytes) is removed.
    mpdu=header(0x88,0x42,0x13,0);iv=ccmpHeader(5);mpdu.insert(mpdu.end(),iv.begin(),iv.end());mpdu.push_back(0);mpdu.push_back(0);
    mpdu.insert(mpdu.end(),body.begin(),body.end());for(int i=0;i<8;++i)mpdu.push_back(0x5a);
    packet=descriptor(mpdu,0x243,true,0x40);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok && m.length==50 &&
          data.receive({out,m.length},m.status,own,ap,security,keys,ethernet,sizeof(ethernet))==22,"trailing MIC/CRC removed");

    // EAPOL M1/M3 from a WMM AP: unprotected QoS Data (TID 7), the pad
    // directly after the 26-byte header (no security header).
    // EAPOL-Key: version 2, type 3, body length 95 (99 bytes with its header).
    V eapol={0xaa,0xaa,3,0,0,0,0x88,0x8e,2,3,0,0x5f};eapol.resize(8+99,0);eapol[12]=2;
    mpdu=header(0x88,0x02,0x20,7);mpdu.push_back(0);mpdu.push_back(0);mpdu.insert(mpdu.end(),eapol.begin(),eapol.end());
    packet=descriptor(mpdu,0x003,true);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Ok && !m.crypt && m.pad==2 &&
          !std::memcmp(out+26,eapol.data(),8),"unprotected QoS EAPOL: pad after the header");
    uint8_t envelope[4096];bool encrypted=true;
    check(SupplicantEapol::receive({out,m.length},m.status,own,ap,keys,envelope,sizeof(envelope),encrypted)==8+99 && !encrypted,
          "QoS EAPOL still reaches the supplicant");

    // Descriptor validation.
    packet=descriptor(mpdu,0x001,true);check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::BadStatus,"CRC/overrun status");
    packet=descriptor(mpdu,0x003,true);put16(packet.data(),static_cast<uint16_t>(mpdu.size()+1));
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Lied,"mpdu_len beyond the packet");
    check(rxMpdu({packet.data(),63},out,sizeof(out),m)==RxLayout::Short,"short descriptor");
    V control=header(0xd4,0,0,-1);packet=descriptor(control,0x003,false);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Control,"control frame");
    V tiny=header(0x88,0x42,0,0);packet=descriptor(tiny,0x243,true);
    check(rxMpdu({packet.data(),packet.size()},out,sizeof(out),m)==RxLayout::Truncated,"IV beyond the MPDU");
    packet=descriptor(expected,0x243,false);check(rxMpdu({packet.data(),packet.size()},out,10,m)==RxLayout::Truncated,"output capacity");
    std::printf("PASS RxFrameTests checks=%u\n",checks);
}
