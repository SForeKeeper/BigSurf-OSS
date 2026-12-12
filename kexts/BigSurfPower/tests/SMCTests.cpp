// SPDX-License-Identifier: GPL-2.0-or-later
#include "../SMCKeys.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
using namespace bsp::smc;
// VirtualSMC kern_vsmcapi.cpp encodeIntSp / encodeSp, then the bytes as they sit in SMC_DATA.
static void oracleIntSp(unsigned integral,int16_t value,uint8_t out[2]) {
    const uint16_t ret=uint16_t(uint16_t(std::abs(value)<<(15U-integral))&0x7fff);
    const uint16_t bits=value<0?uint16_t(ret|0x8000):ret;out[0]=uint8_t(bits>>8);out[1]=uint8_t(bits);
}
static void oracleSp(unsigned integral,double value,uint8_t out[2]) {
    const uint16_t ret=uint16_t(uint16_t(std::fabs(value)*double(1U<<(15-integral)))&0x7fff);
    const uint16_t bits=value<0?uint16_t(ret|0x8000):ret;out[0]=uint8_t(bits>>8);out[1]=uint8_t(bits);
}
// Stats SMC/smc.swift: sp78 as Int16 big endian / 256, sp96 as Int16 / 64.
static double statsDecode(const uint8_t b[2],unsigned fraction) {return double(int16_t(uint16_t(b[0]<<8|b[1])))/double(1U<<fraction);}
struct IO {
    uint64_t pkg=0,core=0,energy[3]={0,0,0};unsigned reads=0;bool fail=false;
    bool read(uint32_t m,uint64_t &v) {
        ++reads;if(fail)return false;
        if(m==PackageThermMSR)v=pkg;else if(m==CoreThermMSR)v=core;
        else if(m==EnergyMSR[0])v=energy[0];else if(m==EnergyMSR[1])v=energy[1];else{assert(m==EnergyMSR[2]);v=energy[2];}
        return true;
    }
};
static const char *name(uint32_t k,char out[5]) {std::memcpy(out,&k,4);out[4]=0;return out;}
int main() {
    // Key names and types as VirtualSMC stores them (memory order 'T','C','0','D').
    {const uint32_t k=key("TC0D");const char *bytes=reinterpret_cast<const char*>(&k);CHECK(bytes[0]=='T'&&bytes[3]=='D');
     CHECK(Sp78==key("sp78")&&Sp96==key("sp96"));}
    // Table: sorted by VirtualSMCKeyValue::compare, every key once, the sources Stats needs.
    for(unsigned variant=0;variant<4;++variant) {
        Key keys[MaxKeys];const bool pp0=variant&1,pp1=variant&2;
        const unsigned n=buildKeys(keys,8,pp0,pp1);CHECK(n==15u+pp0+pp1);
        for(unsigned i=1;i<n;++i)CHECK(order(keys[i-1].name)<order(keys[i].name));
        char text[5];unsigned cores=0,pkg=0,power=0;
        for(unsigned i=0;i<n;++i) {
            name(keys[i].name,text);
            if(keys[i].source==Source::CoreTemp){CHECK(text[0]=='T'&&text[1]=='C'&&text[2]=='0'+keys[i].index&&text[3]=='C');++cores;CHECK(keys[i].type==Sp78);}
            else if(keys[i].source==Source::PackageTemp){++pkg;CHECK(keys[i].type==Sp78&&keys[i].index==0);}
            else {++power;CHECK(keys[i].type==Sp96);
                CHECK((keys[i].source==Source::PackagePower&&keys[i].index==0&&(!std::strcmp(text,"PCPC")||!std::strcmp(text,"PCPR")))||
                      (keys[i].source==Source::CoresPower&&keys[i].index==1&&!std::strcmp(text,"PC0C"))||
                      (keys[i].source==Source::GraphicsPower&&keys[i].index==2&&!std::strcmp(text,"PCPG")));}
        }
        CHECK(cores==8&&pkg==5&&power==2u+pp0+pp1);
        CHECK(!std::strcmp(name(keys[0].name,text),pp0?"PC0C":"PCPC"));CHECK(!std::strcmp(name(keys[n-1].name,text),"TCAD"));
    }
    // Encodings against VirtualSMC's encoders and Stats' decoder.
    for(int c=-127;c<=127;++c){uint8_t a[2],b[2];sp78(c,a);oracleIntSp(7,int16_t(c),b);CHECK(!std::memcmp(a,b,2));if(c>=0)CHECK(statsDecode(a,8)==c);}
    for(uint64_t mw=0;mw<511000;mw+=7){uint8_t a[2],b[2];sp96(mw,a);oracleSp(9,double(mw)/1000.0,b);
        const unsigned x=unsigned(a[0]<<8|a[1]),y=unsigned(b[0]<<8|b[1]);CHECK(x==y || x==y+1); // double rounding at exact multiples
        CHECK(std::fabs(statsDecode(a,6)-double(mw)/1000.0)<1.0/64);}
    {uint8_t a[2];sp96(UINT64_MAX,a);CHECK(a[0]==0x7f&&a[1]==0xff);sp96(1000000,a);CHECK(a[0]==0x7f&&a[1]==0xff);}
    // Cache refresh policy: a read arms, reads within 5 s keep it running once a second, then it stops.
    {CacheClock c;const uint64_t s=1000000000ULL;
     CHECK(noteRead(c,10*s)==0);CHECK(noteRead(c,10*s+1)==NoCall);
     CHECK(afterRefresh(c,10*s+5));CHECK(noteRead(c,11*s)==NoCall);
     CHECK(afterRefresh(c,11*s+5));CHECK(afterRefresh(c,12*s+5));CHECK(afterRefresh(c,15*s+5));
     CHECK(!afterRefresh(c,16*s+5));CHECK(c.armed==0);
     CHECK(noteRead(c,16*s+500000000ULL)==500000005ULL);CHECK(afterRefresh(c,17*s+5));
     CHECK(!afterRefresh(c,30*s));CHECK(noteRead(c,40*s)==0);}
    // Production read path with an operation budget: package 1 read, core 0 reads, power <= 1.
    {Shared s;s.target=UINT64_C(100)<<16;s.unit=14U<<8;IO io;uint8_t d[2]={0xaa,0xbb};unsigned scheduled=0;uint64_t delay=0;
     auto sched=[&](uint64_t ns){++scheduled;delay=ns;};
     Key k[MaxKeys];const unsigned n=buildKeys(k,8,false,false);
     auto find=[&](const char *want){char t[5];for(unsigned i=0;i<n;++i)if(!std::strcmp(name(k[i].name,t),want))return k[i];assert(false);return k[0];};
     io.pkg=uint64_t(52)<<16|1;read(find("TC0D"),s,io,1,d,sched);CHECK(io.reads==1&&statsDecode(d,8)==48&&scheduled==0);
     io.fail=true;d[0]=d[1]=0x11;read(find("TCAD"),s,io,2,d,sched);CHECK(d[0]==0x11&&d[1]==0x11);io.fail=false;
     const unsigned before=io.reads;d[0]=d[1]=0;
     read(find("TC3C"),s,io,5,d,sched);CHECK(io.reads==before&&scheduled==1&&delay==0&&d[0]==0&&d[1]==0); // empty cache: data left
     io.core=(UINT64_C(1)<<31)|(60U<<16);refreshCore(s,io,3);CHECK(io.reads==before+1);
     read(find("TC3C"),s,io,6,d,sched);CHECK(statsDecode(d,8)==40&&scheduled==1);
     io.core=0;refreshCore(s,io,4);read(find("TC4C"),s,io,7,d,sched);CHECK(statsDecode(d,8)==40); // no valid bit: unchanged
     unsigned r=io.reads;io.energy[0]=1000;read(find("PCPC"),s,io,1000,d,sched);CHECK(io.reads==r+1&&d[0]==0&&d[1]==0); // primes
     r=io.reads;io.energy[0]=1000+16384*20;read(find("PCPR"),s,io,1000+PowerNS-1,d,sched);CHECK(io.reads==r); // too soon
     read(find("PCPR"),s,io,1000+1000000000ULL,d,sched);CHECK(io.reads==r+1&&statsDecode(d,6)==20.0);
     r=io.reads;read(find("PCPC"),s,io,1000+1000000001ULL,d,sched);CHECK(io.reads==r&&statsDecode(d,6)==20.0);
     s.energyBusy[0]=1;r=io.reads;read(find("PCPC"),s,io,5000000000ULL,d,sched);CHECK(io.reads==r&&statsDecode(d,6)==20.0);}
    {Energy e;CHECK(energyDue(e,0));energyStep(e,5,0,14U<<8);CHECK(e.milliwatts==0&&!energyDue(e,PowerNS-1)&&energyDue(e,PowerNS));
     energyStep(e,5+16384,1000000000ULL,14U<<8);CHECK(e.milliwatts==1000);
     energyStep(e,0x10,2000000000ULL,14U<<8);CHECK(e.milliwatts==bsp::packageMilliwatts(14U<<8,5+16384,0x10,1000000000ULL));}
    std::printf("SMCTests: PASS checks=%u\n",checks);
}
