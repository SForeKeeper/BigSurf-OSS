// SPDX-License-Identifier: BSD-3-Clause
// What firmware must put on the air for our QoS Data frames. An independent
// CCMP-128 model (IEEE 802.11-2020 12.5.3.3; AAD and nonce exactly as hostap
// wlantest/ccmp.c ccmp_aad_nonce builds them; CCM per RFC 3610 on the pinned,
// hash-verified OpenBSD AES) is first checked against two published vectors:
// RFC 3610 packet vector #1 and IEEE 802.11 M.6.4 (hostap wlantest
// test_vector_ccmp inputs). It is then applied to the exact MPDU the QoS TX
// path builds; the expected ciphertext and MIC were derived with OpenSSL 3.5
// EVP aes-128-ccm from the AAD/nonce literals written out below by hand.
#include "SupplicantData.hpp"
#include <crypto/aes.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
using Bytes8=std::vector<uint8_t>;

// RFC 3610 CCM, M = 8, L = 2, 13-byte nonce. Returns ciphertext || MIC.
static Bytes8 ccm(const uint8_t key[16],const uint8_t nonce[13],const Bytes8 &aad,const Bytes8 &plain) {
    AES_CTX ctx;AES_Setkey(&ctx,key,16);
    uint8_t x[16]={},b[16];
    b[0]=0x40|((8-2)/2)<<3|(2-1);std::memcpy(b+1,nonce,13);b[14]=static_cast<uint8_t>(plain.size()>>8);b[15]=static_cast<uint8_t>(plain.size());
    auto mac=[&](const uint8_t *block){for(int i=0;i<16;++i)x[i]^=block[i];AES_Encrypt(&ctx,x,x);};
    mac(b);
    Bytes8 a;a.push_back(static_cast<uint8_t>(aad.size()>>8));a.push_back(static_cast<uint8_t>(aad.size()));a.insert(a.end(),aad.begin(),aad.end());
    while(a.size()%16)a.push_back(0);
    for(size_t i=0;i<a.size();i+=16)mac(a.data()+i);
    Bytes8 p=plain;while(p.size()%16)p.push_back(0);
    for(size_t i=0;i<p.size();i+=16)mac(p.data()+i);
    Bytes8 out(plain.size()+8);
    uint8_t ctr[16],s[16];ctr[0]=2-1;std::memcpy(ctr+1,nonce,13);
    for(size_t i=0;i<plain.size();i+=16) {
        const unsigned n=static_cast<unsigned>(i/16+1);ctr[14]=static_cast<uint8_t>(n>>8);ctr[15]=static_cast<uint8_t>(n);AES_Encrypt(&ctx,ctr,s);
        for(size_t j=0;j<16 && i+j<plain.size();++j)out[i+j]=plain[i+j]^s[j];
    }
    ctr[14]=ctr[15]=0;AES_Encrypt(&ctx,ctr,s);
    for(int i=0;i<8;++i)out[plain.size()+i]=x[i]^s[i];
    return out;
}
// hostap ccmp_aad_nonce for a three-address frame (no A4, no HT Control).
static void aadNonce(const uint8_t *h,uint64_t pn,Bytes8 &aad,uint8_t nonce[13]) {
    const uint16_t fc0=u16(h);uint16_t fc=fc0;
    const bool data=((fc>>2)&3)==2,qos=data && (fc&0x80);
    nonce[0]=0;
    if(data){fc&=~0x0070;if(qos){fc&=~0x8000;nonce[0]=h[24]&0x0f;}}
    else if(((fc>>2)&3)==0)nonce[0]|=0x10;
    fc&=~(0x0800|0x1000|0x2000);fc|=0x4000;
    aad.assign(2,0);put16(aad.data(),fc);aad.insert(aad.end(),h+4,h+22);
    const uint16_t seq=u16(h+22)&0x000f;aad.push_back(static_cast<uint8_t>(seq));aad.push_back(static_cast<uint8_t>(seq>>8));
    if(qos){aad.push_back(h[24]&0x0f);aad.push_back(0);}
    std::memcpy(nonce+1,h+10,6);for(int i=0;i<6;++i)nonce[7+i]=static_cast<uint8_t>(pn>>(8*(5-i)));
}
static Error accept(void *,const wire::SecurityKey &){return Error::None;}

int main() {
    // RFC 3610 packet vector #1.
    uint8_t k1[16];for(int i=0;i<16;++i)k1[i]=static_cast<uint8_t>(0xc0+i);
    const uint8_t n1[13]={0,0,0,3,2,1,0,0xa0,0xa1,0xa2,0xa3,0xa4,0xa5};
    Bytes8 a1,p1;for(int i=0;i<8;++i)a1.push_back(static_cast<uint8_t>(i));for(int i=0;i<23;++i)p1.push_back(static_cast<uint8_t>(8+i));
    const Bytes8 e1={0x58,0x8c,0x97,0x9a,0x61,0xc6,0x63,0xd2,0xf0,0x66,0xd0,0xc2,0xc0,0xf9,0x89,0x80,0x6d,0x5f,0x6b,0x61,0xda,0xc3,0x84,
                     0x17,0xe8,0xd1,0x2c,0xfd,0xf9,0x26,0xe0};
    check(ccm(k1,n1,a1,p1)==e1,"RFC 3610 packet vector #1");
    // IEEE 802.11 M.6.4 CCMP test vector (non-QoS data, PN 0xB5039776E70C).
    const uint8_t tk[16]={0xc9,0x7c,0x1f,0x67,0xce,0x37,0x11,0x85,0x51,0x4a,0x8a,0x19,0xf2,0xbd,0xd5,0x2f};
    const uint8_t header[24]={0x08,0x48,0xc3,0x2c,0x0f,0xd2,0xe1,0x28,0xa5,0x7c,0x50,0x30,0xf1,0x84,0x44,0x08,0xab,0xae,0xa5,0xb8,0xfc,0xba,0x80,0x33};
    const Bytes8 p2={0xf8,0xba,0x1a,0x55,0xd0,0x2f,0x85,0xae,0x96,0x7b,0xb6,0x2f,0xb6,0xcd,0xa8,0xeb,0x7e,0x78,0xa0,0x50};
    Bytes8 aad;uint8_t nonce[13];aadNonce(header,0xB5039776E70CULL,aad,nonce);
    const Bytes8 e2={0xf3,0xd0,0xa2,0xfe,0x9a,0x3d,0xbf,0x23,0x42,0xa6,0x43,0xe4,0x32,0x46,0xe8,0x0c,0x3c,0x04,0xd0,0x19,
                     0x78,0x45,0xce,0x0b,0x16,0xf9,0x76,0x23};
    check(aad.size()==22 && aad[0]==0x08 && aad[1]==0x40 && !aad[20] && !aad[21],"M.6.4 AAD: FC masked, SC 0x3380 reduced to fragment 0");
    check(ccm(tk,nonce,aad,p2)==e2,"IEEE 802.11 M.6.4 encrypted MPDU and MIC");

    // The QoS Data frame our TX path builds for a broadcast DHCP-like MSDU.
    const uint8_t own[6]={2,0x11,0x22,0x33,0x44,0x55},ap[6]={2,0xaa,0xbb,0xcc,0xdd,0xee};
    uint8_t ethernet[22]={0xff,0xff,0xff,0xff,0xff,0xff,2,0x11,0x22,0x33,0x44,0x55,8,0,0x45,0,0,0x1c,0,0,0x40,0};
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};SupplicantSecurity security;security.associate(ap,true);
    check(keys.install(0,false,tk,16,0,0,nullptr,accept)==Error::None && keys.install(1,true,tk,16,0,0,nullptr,accept)==Error::None &&
          security.port(1,keys)==Error::None,"authorized RSN port");
    uint8_t frame[64]={};
    const auto size=SupplicantData::transmit({ethernet,sizeof(ethernet)},own,ap,0x123,security,keys,frame,sizeof(frame),0);
    check(size==42,"QoS MPDU size");
    aadNonce(frame,1,aad,nonce);
    // AAD: FC 88 41 (QoS subtype bit kept, protected), A1 AP, A2 STA, A3 DA,
    // SC 0 (sequence masked), QC TID 0 / 00. Nonce: priority 0, A2, PN 1.
    const Bytes8 qosAad={0x88,0x41, 2,0xaa,0xbb,0xcc,0xdd,0xee, 2,0x11,0x22,0x33,0x44,0x55, 0xff,0xff,0xff,0xff,0xff,0xff, 0,0, 0,0};
    const uint8_t qosNonce[13]={0, 2,0x11,0x22,0x33,0x44,0x55, 0,0,0,0,0,1};
    check(aad==qosAad && !std::memcmp(nonce,qosNonce,13),"QoS AAD and nonce");
    const Bytes8 body(frame+26,frame+42);
    check(body[0]==0xaa && body[1]==0xaa && body[2]==3,"CCMP protects LLC/SNAP directly after the QoS header (no pad)");
    const Bytes8 e3={0xc8,0x31,0x26,0x02,0xb6,0xc9,0x71,0xe5,0x1f,0x22,0x7d,0x3d,0x09,0xb5,0xf1,0x21,
                     0x88,0x36,0x95,0x5d,0xf2,0x34,0x00,0x7c};
    check(ccm(tk,nonce,aad,body)==e3,"QoS TID 0 CCMP vector");
    // Retry, power management, more data, EOSP/ack-policy/A-MSDU bits and the
    // sequence number never enter the AAD.
    uint8_t varied[42];std::memcpy(varied,frame,42);varied[1]|=0x38;varied[22]=0x70;varied[23]=0x45;varied[24]|=0x70;varied[25]=0x12;
    Bytes8 variedAad;uint8_t variedNonce[13];aadNonce(varied,1,variedAad,variedNonce);
    check(variedAad==qosAad && !std::memcmp(variedNonce,qosNonce,13),"masked FC/SC/QC fields");
    // TID 5: priority and QC TID follow the frame.
    const auto tid5=SupplicantData::transmit({ethernet,sizeof(ethernet)},own,ap,0x123,security,keys,frame,sizeof(frame),5);
    check(tid5==42 && frame[24]==5,"TID 5 MPDU");
    aadNonce(frame,2,aad,nonce);
    check(aad[22]==5 && !aad[23] && nonce[0]==5 && nonce[12]==2,"TID 5 AAD QC and nonce priority");
    const Bytes8 e4={0x5f,0xf9,0x93,0x55,0xbd,0x87,0x0a,0x5f,0x5c,0xa3,0x52,0xdb,0xa3,0x58,0xd5,0xf2,
                     0x1e,0x27,0x94,0x64,0x63,0x02,0xbc,0xc4};
    check(ccm(tk,nonce,aad,Bytes8(frame+26,frame+42))==e4,"QoS TID 5 CCMP vector");
    std::printf("PASS CcmpVectorTests checks=%u\n",checks);
}
