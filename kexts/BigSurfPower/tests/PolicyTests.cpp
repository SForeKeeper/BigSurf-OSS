// SPDX-License-Identifier: GPL-2.0-or-later
#include "../Policy.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
bsp::CPU cpu(unsigned type=0x40,unsigned apic=0) {
 bsp::CPU c;c.seen=c.valid=c.capsKnown=c.requestKnown=true;c.type=type;c.apic=apic;c.signature=0xb06d1;
 c.features=(1U<<7)|(1U<<10);c.caps=0x0a285064;return c;
}
struct IO {
 uint64_t enable=0,request=0,caps=0x0a285064;unsigned calls=0,fail=0;bool corrupt=false;
 bool write(uint32_t m,uint64_t v){if(++calls==fail)return false;if(m==bsp::Enable)enable|=v;else{assert(m==bsp::Request);request=v;}return true;}
 bool read(uint32_t m,uint64_t &v){if(++calls==fail)return false;v=m==bsp::Enable?enable:m==bsp::Capabilities?caps:request;if(corrupt&&m==bsp::Request)v^=1;return true;}
};
int main(){
 auto c=cpu();c.original=UINT64_C(0x8000011201020304);CHECK(bsp::policy(c));CHECK(c.proposed==UINT64_C(0x800001128000500a));
 bsp::Options o;o.turbo=true;CHECK(bsp::policy(c,o));CHECK(c.proposed==UINT64_C(0x800001128000640a));
 o={};o.p.minimum=20;o.p.maximum=70;o.p.epp=192;o.p.eppSpecified=true;
 CHECK(bsp::policy(c,o));CHECK(c.proposed==UINT64_C(0x80000112c0004614));
 auto e=cpu(0x20);CHECK(bsp::policy(e,o));CHECK(e.proposed==0x8000500a);
 for(unsigned bit=32;bit<64;++bit)if(bit!=42){c=cpu();c.original=UINT64_C(1)<<bit;CHECK(bsp::policy(c));CHECK((c.proposed&(UINT64_C(1)<<bit))!=0);}
 c=cpu();c.features=1U<<7;c.original=0x5a123456;CHECK(bsp::policy(c));CHECK(c.proposed==0x5a00500a);CHECK(c.ownedMask==0xffffff);CHECK(!bsp::policy(c,o));
 c=cpu();c.original=bsp::PackageControl;CHECK(!bsp::policy(c));o={};o.clearPackage=true;CHECK(!bsp::policy(c,o));c.features|=1U<<11;CHECK(bsp::policy(c,o));CHECK(c.proposed==0x8000500a);
 c=cpu();o={};o.p.maximum=90;CHECK(!bsp::policy(c,o));o.turbo=true;CHECK(bsp::policy(c,o));o.p.minimum=9;CHECK(!bsp::policy(c,o));o.p.minimum=91;CHECK(!bsp::policy(c,o));
 for(unsigned low=0;low<256;++low)for(unsigned guaranteed=0;guaranteed<256;++guaranteed){c=cpu();c.caps=255|(guaranteed<<8)|(low<<16)|(low<<24);CHECK(bsp::policy(c)==(guaranteed!=0&&low<=guaranteed));}
 for(unsigned efficient=0;efficient<256;++efficient){c=cpu();c.caps=(c.caps&~UINT64_C(0xff0000))|(uint64_t(efficient)<<16);CHECK(bsp::policy(c));}
 // An all-zero capability read is invalid: it would write maximum 0.
 c=cpu();c.caps=0x00000000;CHECK(!bsp::policy(c));c.caps=0x0a285000;CHECK(!bsp::policy(c));
 c.requestKnown=false;CHECK(!bsp::policy(c));c.requestKnown=true;c.capsKnown=false;CHECK(!bsp::policy(c));
 c=cpu();c.caps=0x0a280564;CHECK(!bsp::policy(c));o={};o.turbo=true;CHECK(bsp::policy(c,o)&&c.proposed==0x8000640a);
 c=cpu();c.caps=0x0a287f64;CHECK(!bsp::policy(c));CHECK(bsp::policy(c,o));
 bsp::CPU list[bsp::MaxCPUs]{};for(unsigned i=0;i<8;++i)list[i*2]=cpu(i<4?0x40:0x20,100+i*3);
 CHECK(bsp::topology(list,8));CHECK(bsp::topologyIdentity(list,8));list[0].valid=false;CHECK(bsp::topologyIdentity(list,8));CHECK(!bsp::topology(list,8));list[0].valid=true;CHECK(!bsp::topology(list,7));list[2].apic=list[0].apic;CHECK(!bsp::topology(list,8));
 const char *bad[]={"pmin","pmin=","pmin=-1","pmin=+1","pmin=0x10","Pmin=1","x=1","pmin=256","pmin=1,pmin=2","pmin=1,",",pmin=1","turbo=2","package=2","sample=99","sample=60001","sample=999999999999999999999999999999","pmin=1x","pmin=2,pmax=1","pmin=1,,pmax=2"," pmin=1"};
 for(auto s:bad){o={};o.p.minimum=77;CHECK(!bsp::parseOptions(s,o));CHECK(o.p.minimum==77);}
 o={};CHECK(!bsp::parseOptions("",o));CHECK(!bsp::parseOptions(nullptr,o));CHECK(o.sampleMS==1000&&o.p.epp==128&&!o.hwpSpecified&&!o.sampleSpecified);
 CHECK(bsp::parseOptions("pmin=20,pmax=70,pepp=192,emin=10,emax=60,eepp=255,turbo=1,package=1,sample=100",o));CHECK(o.p.minimum==20&&o.e.maximum==60&&o.p.epp==192&&o.e.epp==255&&o.sampleMS==100&&o.turbo&&o.clearPackage);
 CHECK(bsp::parseOptions("sample=60000",o));CHECK(o.sampleMS==60000&&o.sampleSpecified&&!o.hwpSpecified);CHECK(bsp::parseOptions("pepp=0",o));CHECK(o.hwpSpecified&&!o.sampleSpecified&&o.p.eppSpecified);
 for(unsigned fail=0;fail<=4;++fail){c=cpu();c.original=0x1234;CHECK(bsp::policy(c));IO io;io.fail=fail;bsp::apply(c,io,bsp::Options{});CHECK(c.touched&&c.applied==(fail==0));io.fail=0;bsp::restore(c,io);CHECK(c.restored&&io.request==0x1234);if(fail!=1)CHECK(io.enable==1);}
 c=cpu();CHECK(bsp::policy(c));IO io;io.corrupt=true;bsp::apply(c,io,bsp::Options{});CHECK(!c.applied&&c.error==2);bsp::restore(c,io);CHECK(!c.restored);
 // HWP disabled at capture: CAPABILITIES and REQUEST are read after enable, then the full policy applies.
 auto off=[](){bsp::CPU c=cpu();c.capsKnown=c.requestKnown=false;c.caps=0;c.original=0;return c;};
 c=off();CHECK(bsp::admissible(c,bsp::Options{}));CHECK(!bsp::policy(c));
 {bsp::CPU on=off();on.enable=1;CHECK(!bsp::admissible(on,bsp::Options{}));}
 {o={};o.p.eppSpecified=true;bsp::CPU n=off();n.features=1U<<7;CHECK(!bsp::admissible(n,o));o={};o.clearPackage=true;CHECK(!bsp::admissible(n,o));}
 {IO io;io.request=UINT64_C(0x1200000000)|0x80002b0c;bsp::apply(c,io,bsp::Options{});CHECK(c.applied&&c.capsKnown&&c.requestKnown&&c.caps==0x0a285064);
  CHECK(c.original==(UINT64_C(0x1200000000)|0x80002b0c)&&io.request==(UINT64_C(0x1200000000)|0x8000500a));bsp::restore(c,io);CHECK(c.restored&&io.request==c.original);}
 c=off();{IO io;io.request=bsp::PackageControl;bsp::apply(c,io,bsp::Options{});CHECK(!c.applied&&c.error==7&&io.request==bsp::PackageControl);bsp::restore(c,io);CHECK(c.restored&&io.request==bsp::PackageControl);}
 c=off();{IO io;io.caps=0x0a285000;bsp::apply(c,io,bsp::Options{});CHECK(!c.applied&&c.error==7&&io.request==0);}
 c=off();{IO io;io.fail=3;bsp::apply(c,io,bsp::Options{});CHECK(!c.applied&&c.error==6&&!c.capsKnown);bsp::restore(c,io);CHECK(c.restored&&io.request==0);}
 c=off();{IO io;io.fail=4;bsp::apply(c,io,bsp::Options{});CHECK(!c.applied&&c.error==4&&!c.requestKnown);bsp::restore(c,io);CHECK(c.restored&&io.request==0);}
 std::printf("PolicyTests: PASS checks=%u\n",checks);
}
