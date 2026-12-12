// SPDX-License-Identifier: GPL-2.0-or-later
#include "../Telemetry.hpp"
#include "../OffCore.hpp"
#include <cassert>
#include <cstdio>
#include <cstdint>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
static uint64_t oracle(uint64_t n,uint64_t d){if(!d)return 0;const unsigned __int128 q=(static_cast<unsigned __int128>(n)*1000000)/d;return q>UINT64_MAX?UINT64_MAX:static_cast<uint64_t>(q);}
int main(){
 const uint64_t v[]={0,1,2,3,7,10,999999,1000000,1000001,UINT64_MAX/1000000,UINT64_MAX/1000000+1,UINT64_MAX/2,UINT64_MAX-1,UINT64_MAX};
 for(auto n:v)for(auto d:v)CHECK(bsp::ratioPPM(n,d)==oracle(n,d));
 for(unsigned b=0;b<64;++b){const uint64_t n=UINT64_C(1)<<b;for(auto d:v){CHECK(bsp::ratioPPM(n,d)==oracle(n,d));CHECK(bsp::ratioPPM(n-1,d)==oracle(n-1,d));}}
 uint64_t rng=0x44b7;for(unsigned i=0;i<10000;++i){rng=rng*6364136223846793005ULL+1442695040888963407ULL;const auto n=rng;rng=rng*6364136223846793005ULL+1442695040888963407ULL;CHECK(bsp::ratioPPM(n,rng)==oracle(n,rng));}
 bsp::Sample p;p.aperf=100;p.mperf=200;p.tsc=1000;p.timeNS=10000;p.generation=4;p.apic=99;p.valid=p.topologyValid=p.online=true;
 auto c=p;c.aperf=700;c.mperf=600;c.tsc=3000;c.timeNS=20000;auto out=bsp::interval(p,c);
 CHECK(out.valid&&out.aperf==600&&out.mperf==400&&out.tsc==2000&&out.timeNS==10000&&out.activeRatioPPM==1500000&&out.wallRatioPPM==300000);
 for(unsigned which=0;which<14;++which){auto a=p,b=c;switch(which){case 0:a.valid=false;break;case 1:b.valid=false;break;case 2:a.topologyValid=false;break;case 3:b.topologyValid=false;break;case 4:a.online=false;break;case 5:b.online=false;break;case 6:b.generation++;break;case 7:b.apic++;break;case 8:b.timeNS=a.timeNS;break;case 9:b.timeNS=a.timeNS-1;break;case 10:b.tsc=a.tsc;break;case 11:b.mperf=a.mperf;break;case 12:b.mperf=a.mperf-1;break;case 13:b.aperf=a.aperf-1;break;}CHECK(!bsp::interval(a,b).valid);}
 c.aperf=p.aperf;out=bsp::interval(p,c);CHECK(out.valid&&out.activeRatioPPM==0&&out.wallRatioPPM==0);
 bsp::Counter prev;auto first=bsp::counterSample(prev,100,true,4,true);CHECK(first.valid&&!first.deltaValid);auto next=bsp::counterSample(first,120,true,4,true);CHECK(next.deltaValid&&next.delta==20);
 CHECK(!bsp::counterSample(first,120,true,5,true).deltaValid);CHECK(!bsp::counterSample(first,120,true,4,false).deltaValid);CHECK(!bsp::counterSample(first,99,true,4,true).deltaValid);CHECK(!bsp::counterSample(first,120,false,4,true).deltaValid);CHECK(bsp::counterSample(first,100,true,4,true).deltaValid);

 auto failed=bsp::counterSample(first,999,false,4,true);CHECK(!failed.valid&&!failed.deltaValid&&failed.raw==999&&failed.generation==4&&failed.delta==0);
 auto recovered=bsp::counterSample(failed,1000,true,4,true);CHECK(recovered.valid&&!recovered.deltaValid);auto stable=bsp::counterSample(recovered,1000,true,4,true);CHECK(stable.deltaValid&&stable.delta==0);
 auto reset=bsp::counterSample(first,1,true,5,true);CHECK(reset.valid&&!reset.deltaValid&&reset.generation==5);auto resumed=bsp::counterSample(reset,11,true,5,true);CHECK(resumed.deltaValid&&resumed.delta==10);
 auto huge=first;huge.raw=0;auto max=bsp::counterSample(huge,UINT64_MAX,true,4,true);CHECK(max.deltaValid&&max.delta==UINT64_MAX);CHECK(!bsp::counterSample(max,0,true,4,true).deltaValid);
 // Thermal decode (coretemp.c): TjMax 105, readout 40 below -> 65 C; bit 31 gates core status only.
 {auto t=bsp::thermal(UINT64_C(105)<<16,(UINT64_C(1)<<31)|(40U<<16)|1|(1U<<10),true);CHECK(t.valid&&t.celsius==65&&t.prochot&&t.powerLimit&&!t.critical);
  CHECK(!bsp::thermal(UINT64_C(105)<<16,40U<<16,true).valid);CHECK(bsp::thermal(UINT64_C(105)<<16,40U<<16,false).celsius==65);
  CHECK(!bsp::thermal(0,(UINT64_C(1)<<31),true).valid);CHECK(bsp::thermal(UINT64_C(100)<<16,(UINT64_C(1)<<31)|(0x7fU<<16)|(1U<<4),true).celsius==100-127);
  CHECK(bsp::thermal(UINT64_C(100)<<16,(UINT64_C(1)<<31)|(1U<<4),true).critical);}
 // RAPL: ESU 14 -> 61.035 uJ/count. 16384 counts = 1 J over 1 s = 1000 mW; wrap is handled.
 CHECK(bsp::packageMilliwatts(14U<<8,0,16384,1000000000)==1000);CHECK(bsp::packageMilliwatts(14U<<8,0xffffc000u,0,1000000000)==1000);
 CHECK(bsp::packageMilliwatts(14U<<8,0,16384*20,1000000000)==20000);CHECK(bsp::packageMilliwatts(0,0,100,1000)==0);CHECK(bsp::packageMilliwatts(14U<<8,0,100,0)==0);
 CHECK(bsp::packageMilliwatts(1U<<8,0,UINT32_MAX,1)>0);
 // one second at sample=100 with the kext's call pattern. The publisher runs every 100 ms and
 // rendezvouses only on its first run; CPU 0 switches every 1 ms, CPU 3 every 37 ms, CPU 7 never
 // (idle). Each CPU samples itself at most once per period and an idle CPU is never touched.
 {const uint64_t period=100000000;uint64_t last[8]={};unsigned samples[8]={},rendezvous=0;
  for(unsigned publish=0;publish<10;++publish){if(bsp::publishRendezvous(publish))++rendezvous;}
  CHECK(rendezvous==1);
  for(uint64_t t=1000000;t<=1000000000;t+=1000000){
   if(bsp::sampleDue(last[0],t,period))++samples[0];
   if(t%37000000==0&&bsp::sampleDue(last[3],t,period))++samples[3];}
  CHECK(samples[0]==10&&samples[3]==9&&samples[7]==0);
  // Never two samples inside one period, whatever the switch rate.
  uint64_t l=0,prev=0;bool first=true;for(uint64_t t=5;t<3000000000ULL;t+=777777){if(bsp::sampleDue(l,t,period)){CHECK(first||t-prev>=period);prev=t;first=false;}}
  // A clock that reads below the last sample (CPU slot reused) samples again.
  uint64_t back=500;CHECK(bsp::sampleDue(back,400,period)&&back==400);CHECK(!bsp::sampleDue(back,400+period-1,period));CHECK(bsp::sampleDue(back,400+period,period));}
 // the publisher copies a CPU's sample only when no write overlapped the copy.
 {bsp::Seq s;int copies=0;CHECK(bsp::readConsistent(s,[&]{++copies;})&&copies==1);
  bsp::writeBegin(s);copies=0;CHECK(!bsp::readConsistent(s,[&]{++copies;})&&copies==0);bsp::writeEnd(s);CHECK(s.value==2);
  copies=0;CHECK(!bsp::readConsistent(s,[&]{++copies;bsp::writeBegin(s);bsp::writeEnd(s);},3)&&copies==3);
  copies=0;bool once=true;CHECK(bsp::readConsistent(s,[&]{++copies;if(once){once=false;bsp::writeBegin(s);bsp::writeEnd(s);}})&&copies==2);}
 // energyStart and energySample (the engine's start probe and 1 s tick) against an MSR
 // double. ESU 14: 16384 counts are 1 J, so 16384 counts in 1 s are 1000 mW.
 {using S=bsp::EnergyState;const uint64_t s=1000000000ULL;
  struct IO {
   uint64_t unit=14U<<8,pkg=0,psys=0;bool unitFault=false,psysFault=false;unsigned reads=0;
   bool read(uint32_t m,uint64_t &v) {
    ++reads;
    if(m==bsp::RaplUnitMSR){v=unit;return !unitFault;}
    if(m==bsp::PackageEnergyMSR){v=pkg;return true;}
    assert(m==bsp::PlatformEnergyMSR);v=psys;return !psysFault;
   }
  };
  // Both counters count. The probe is the first sample, so the first tick already has a rate; the
  // upper MSR bits are reserved and ignored.
  {IO io;io.pkg=(UINT64_C(0xabc)<<32)|1000;io.psys=5000;bsp::EnergyMeter m;
   bsp::energyStart(m,io,10*s,1);CHECK(io.reads==3&&m.unitOK&&m.package.present&&m.platform.present);
   CHECK(m.package.state==S::Priming&&m.platform.state==S::Priming&&m.package.milliwatts==0);
   io.pkg+=16384*4;io.psys+=16384*9;io.reads=0;bsp::energySample(m,io,11*s,1);
   CHECK(io.reads==2&&m.intervalNS==s&&m.package.state==S::Counting&&m.package.milliwatts==4000);
   CHECK(m.platform.state==S::Counting&&m.platform.milliwatts==9000);
   // A tick that ran 2 s after the last one divides by its own interval.
   io.pkg+=16384*4;io.psys+=16384*9;bsp::energySample(m,io,13*s,1);
   CHECK(m.intervalNS==2*s&&m.package.milliwatts==2000&&m.platform.milliwatts==4500);
   // The 32-bit counter wraps between two ticks.
   io.pkg=0xffffe000u;io.psys=0xfffff000u;bsp::energySample(m,io,14*s,1);
   io.pkg=0x2000;io.psys=0x1f000;bsp::energySample(m,io,15*s,1);
   CHECK(m.package.state==S::Counting&&m.package.milliwatts==1000&&m.platform.state==S::Counting&&m.platform.milliwatts==8000);
   // A sleep lies between two ticks (the generation moved): that tick only primes, and the next
   // one has a rate again. The same holds for a clock that is not past the last sample.
   io.pkg+=16384*500;io.psys+=16384*900;bsp::energySample(m,io,600*s,2);
   CHECK(m.intervalNS==0&&m.package.state==S::Priming&&m.platform.state==S::Priming&&m.platform.milliwatts==0);
   io.pkg+=16384;io.psys+=16384*2;bsp::energySample(m,io,601*s,2);
   CHECK(m.package.milliwatts==1000&&m.platform.milliwatts==2000);
   io.pkg+=16384;io.psys+=16384;bsp::energySample(m,io,601*s,2);CHECK(m.package.state==S::Priming&&m.platform.state==S::Priming);}
  // The board does not feed the platform counter: it reads 0 at the probe. The domain is absent
  // and never read again; the package keeps its rate.
  {IO io;io.pkg=1000;bsp::EnergyMeter m;bsp::energyStart(m,io,10*s,1);
   CHECK(io.reads==3&&m.package.present&&!m.platform.present&&m.platform.state==S::Zero);
   io.pkg+=16384;io.psys=777;io.reads=0;bsp::energySample(m,io,11*s,1);
   CHECK(io.reads==1&&m.package.milliwatts==1000&&m.platform.state==S::Zero&&m.platform.milliwatts==0);}
  // The platform MSR is not implemented and the read raises #GP: absent, one fault for the boot.
  {IO io;io.pkg=1000;io.psys=5000;io.psysFault=true;bsp::EnergyMeter m;bsp::energyStart(m,io,10*s,1);
   CHECK(io.reads==3&&!m.platform.present&&m.platform.state==S::Fault);
   io.pkg+=16384;io.reads=0;bsp::energySample(m,io,11*s,1);
   CHECK(io.reads==1&&m.package.state==S::Counting&&m.platform.state==S::Fault&&m.platform.milliwatts==0);}
  // The platform counter holds a non-zero value and does not advance: stalled at every tick, with
  // no rate, while it is still read; once it advances it counts.
  {IO io;io.pkg=1000;io.psys=4242;bsp::EnergyMeter m;bsp::energyStart(m,io,10*s,1);CHECK(m.platform.present);
   for(unsigned i=1;i<=3;++i){io.pkg+=16384;io.reads=0;bsp::energySample(m,io,(10+i)*s,1);
    CHECK(io.reads==2&&m.platform.state==S::Stalled&&m.platform.milliwatts==0&&m.package.milliwatts==1000);}
   io.psys+=16384*3;bsp::energySample(m,io,14*s,1);CHECK(m.platform.state==S::Counting&&m.platform.milliwatts==3000);}
  // No usable unit (the read faults, or ESU 0): neither counter is probed or read afterwards.
  for(unsigned which=0;which<2;++which){IO io;io.pkg=1000;io.psys=5000;if(which)io.unit=0;else io.unitFault=true;
   bsp::EnergyMeter m;bsp::energyStart(m,io,10*s,1);
   CHECK(io.reads==1&&!m.unitOK&&m.package.state==S::Fault&&m.platform.state==S::Fault);
   io.pkg+=16384;io.psys+=16384;io.reads=0;bsp::energySample(m,io,11*s,1);
   CHECK(io.reads==0&&m.package.state==S::Fault&&m.package.milliwatts==0&&m.platform.milliwatts==0);}}
 // Standby telemetry suppression (Telemetry.hpp StandbyTelemetryGate, BigSurfPower.cpp offCoreEntry/telemetryOffCore/sample):
 // OffCore.hpp continues forwarding every context switch to BigSurfSched while telemetryOffCore skips sampleDue/sampleLocal
 // and sample() counts skipped ticks without re-arming; after a 65 s dark interval with localSampling live and
 // lifecycle.generation unchanged, an idle CPU retains sample.topologyValid and a switching CPU produces valid deltas.
 {bsp::StandbyTelemetryGate gate;
  bsp::TelemetryResume resumed;
  // Resume when not quieted is a no-op and never schedules recurringCall.
  bsp::resumeTelemetry(gate,true,true,resumed);
  CHECK(!resumed.wasQuiet&&!resumed.paused&&!resumed.scheduleCall&&resumed.skipped==0);
  CHECK(!bsp::telemetryQuieted(gate)&&!bsp::skipTelemetrySample(gate));

  static unsigned forwarded;forwarded=0;
  struct Peer { static void onSwitch(uint64_t,int,uint64_t,int) { ++forwarded; } };
  bsp::offcore::Block block {bsp::offcore::Version,sizeof(bsp::offcore::Block),1,nullptr};
  CHECK(bsp::offcore::registerClient(&block,&Peer::onSwitch)==bsp::offcore::Reg::Registered);

  const uint64_t period=1000000000ULL;
  uint64_t last[2]={9500000000ULL,9500000000ULL};
  bsp::Sample cpu0 {}, cpu4 {};
  cpu0.valid=cpu0.topologyValid=cpu0.online=true;cpu0.generation=1;cpu0.apic=0;cpu0.timeNS=9500000000ULL;cpu0.tsc=20000000000ULL;cpu0.aperf=1000;cpu0.mperf=2000;
  cpu4=cpu0;cpu4.apic=8;
  bsp::Counter res0=bsp::counterSample({},5000,true,1,true);

  bsp::pauseTelemetry(gate,true);
  CHECK(bsp::telemetryQuieted(gate));
  // Double pause does not clear an already-counted skipped tick.
  CHECK(bsp::skipTelemetrySample(gate));
  bsp::pauseTelemetry(gate,false);
  CHECK(bsp::telemetryQuieted(gate)&&gate.paused);

  unsigned localSamples=0;
  for(uint64_t t=10000000000ULL;t<=75000000000ULL;t+=100000000ULL) {
   bsp::offcore::forward(block,1,0,t,1);
   if(!bsp::telemetryQuieted(gate) && bsp::sampleDue(last[0],t,period))++localSamples;
  }
  CHECK(forwarded==651&&localSamples==0&&last[0]==9500000000ULL);

  // Wake exit clears quiet and re-arms recurringCall when telemetry and lifecycle are live.
  bsp::resumeTelemetry(gate,true,true,resumed);
  CHECK(resumed.wasQuiet&&resumed.paused&&resumed.scheduleCall&&resumed.skipped==1&&!bsp::telemetryQuieted(gate));
  // CPU 4 stayed idle across the 65 s gap: its pre-standby sample remains topologyValid for sample().
  CHECK(cpu4.topologyValid&&cpu4.valid&&cpu4.generation==1);
  // CPU 0 switches at 75.2 s: sampleDue fires once and interval/counterSample remain valid across the 65.7 s gap.
  CHECK(bsp::sampleDue(last[0],75200000000ULL,period)&&last[0]==75200000000ULL);
  bsp::Sample next0=cpu0;next0.timeNS=75200000000ULL;next0.tsc=160000000000ULL;next0.aperf=9000;next0.mperf=18000;
  const auto iv=bsp::interval(cpu0,next0);
  const auto nextRes0=bsp::counterSample(res0,500000,true,1,true);
  CHECK(iv.valid&&iv.timeNS==65700000000ULL&&nextRes0.deltaValid&&nextRes0.delta==495000);

  // Without -bsp-telemetry, quiet still guards the standby interval while paused and scheduleCall stay false;
  // with lifecycle stopped at exit, scheduleCall stays false even when telemetry was enabled.
  bsp::pauseTelemetry(gate,false);
  bsp::resumeTelemetry(gate,false,true,resumed);
  CHECK(resumed.wasQuiet&&!resumed.paused&&!resumed.scheduleCall&&resumed.skipped==0);
  bsp::pauseTelemetry(gate,true);
  bsp::resumeTelemetry(gate,true,false,resumed);
  CHECK(resumed.wasQuiet&&resumed.paused&&!resumed.scheduleCall);}
 std::printf("TelemetryTests: PASS checks=%u seed=0x44b7\n",checks);
}
