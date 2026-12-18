#include "../Firmware.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
#include <thread>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
using Bytes=std::vector<uint8_t>;
static void put(Bytes &b,unsigned at,uint32_t n){for(unsigned i=0;i<4;++i)b.at(at+i)=uint8_t(n>>(i*8));}
static void finish(Bytes &b){put(b,4,uint32_t(b.size()));b.at(9)=0;unsigned sum=0;for(auto x:b)sum+=x;b.at(9)=uint8_t(0-sum);}
static Bytes madt(){Bytes b(68);b[0]='A';b[1]='P';b[2]='I';b[3]='C';b[44]=0;b[45]=8;b[46]=7;b[47]=42;put(b,48,1);b[52]=9;b[53]=16;put(b,56,0x1234);put(b,60,1);put(b,64,19);finish(b);return b;}
int main(){
 auto good=madt();bsp::firmware::Map m;CHECK(bsp::firmware::parseMADT(good.data(),good.size(),m));CHECK(m.count==2);uint32_t apic=999;CHECK(bsp::firmware::mapUID(m,7,apic)&&apic==42);CHECK(bsp::firmware::mapUID(m,19,apic)&&apic==0x1234);CHECK(!bsp::firmware::mapUID(m,42,apic));
 for(unsigned n=0;n<44;++n)CHECK(!bsp::firmware::parseMADT(good.data(),n,m));CHECK(!bsp::firmware::parseMADT(nullptr,68,m));
 for(unsigned variant=0;variant<12;++variant){auto b=good;bool repair=true;switch(variant){case 0:b[0]='X';break;case 1:b[10]^=1;repair=false;break;case 2:put(b,4,67);repair=false;break;case 3:put(b,4,UINT32_MAX);repair=false;break;case 4:b[45]=0;break;case 5:b[45]=1;break;case 6:b[45]=7;break;case 7:b[53]=15;break;case 8:b[53]=100;break;case 9:put(b,64,7);break;case 10:put(b,56,42);break;case 11:b.push_back(1);break;}if(repair)finish(b);CHECK(!bsp::firmware::parseMADT(b.data(),b.size(),m));}
 auto b=good;put(b,60,0);finish(b);CHECK(bsp::firmware::parseMADT(b.data(),b.size(),m));CHECK(!bsp::firmware::mapUID(m,19,apic));
 b=good;b[46]=0;b[47]=0;finish(b);CHECK(bsp::firmware::parseMADT(b.data(),b.size(),m));CHECK(bsp::firmware::mapUID(m,0,apic)&&apic==0);
 b=good;b.insert(b.end(),{0x77,2});finish(b);CHECK(bsp::firmware::parseMADT(b.data(),b.size(),m)&&m.count==2);
 // Disabled LAPIC and x2APIC slots can repeat an enabled UID or APIC ID and exceed map capacity.
 b=good;
 for(unsigned slot=0;slot<bsp::firmware::MaxMappings;++slot) {
  b.insert(b.end(),{0,8,7,42,0,0,0,0});
  b.insert(b.end(),{9,16,0,0,0x34,0x12,0,0,0,0,0,0,19,0,0,0});
 }
 finish(b);
 CHECK(bsp::firmware::parseMADT(b.data(),b.size(),m)&&m.count==2);
 CHECK(bsp::firmware::mapUID(m,7,apic)&&apic==42);
 CHECK(bsp::firmware::mapUID(m,19,apic)&&apic==0x1234);
 const uint8_t resource[17]={0x82,12,0,0x7f,1,2,0,0x20,0,0,0,0,0,0,0,0x79,0};bsp::firmware::Candidate s;CHECK(bsp::firmware::parseCSTResource(resource,17,s)&&s.valid&&s.hint==0x20&&!s.busMasterCheck);
 for(unsigned n=0;n<17;++n)CHECK(!bsp::firmware::parseCSTResource(resource,n,s));CHECK(!bsp::firmware::parseCSTResource(nullptr,17,s));
 const unsigned offsets[]={0,1,2,3,5,8,9,10,11,12,13,14,15};for(auto at:offsets){Bytes r(resource,resource+17);r[at]^=0x80;CHECK(!bsp::firmware::parseCSTResource(r.data(),r.size(),s));}
 for(unsigned flags=0;flags<256;++flags){Bytes r(resource,resource+17);r[6]=uint8_t(flags);CHECK(bsp::firmware::parseCSTResource(r.data(),r.size(),s));CHECK(s.busMasterCheck==bool(flags&2));}
 Bytes r(resource,resource+17);r[6]=2;CHECK(bsp::firmware::parseCSTResource(r.data(),17,s)&&s.busMasterCheck);
 r.assign(resource,resource+17);unsigned sum=0;for(auto x:r)sum+=x;r[16]=uint8_t(0-sum);CHECK(bsp::firmware::parseCSTResource(r.data(),17,s));r[16]^=1;CHECK(!bsp::firmware::parseCSTResource(r.data(),17,s));
 bsp::CPU c;c.seen=true;c.leaf1c=8;c.monitorFlags=3;c.monitorMin=c.monitorMax=64;c.mwait=0x10002020;
 // arch_acpi_set_proc_cap_bits: MWAIT only gives C_CAPABILITY_SMP|SMP_T_SWCOORD.
 CHECK(bsp::firmware::processorCapabilities(c)==0x39aU);
 bsp::CPU noMwait=c;noMwait.leaf1c=0;CHECK(bsp::firmware::processorCapabilities(noMwait)==0x09aU);
 // This Surface's CPU: EST, MWAIT, ACPI, HWP -> 0x1bbf, as Linux sends.
 bsp::CPU lnl=c;lnl.leaf1c=(1U<<7)|(1U<<3);lnl.leaf1d=1U<<22;lnl.features=1U<<7;CHECK(bsp::firmware::processorCapabilities(lnl)==0x1bbfU);
 uint8_t osc[8]{};bsp::firmware::buildOSCBuffer(0x319U,osc);
 CHECK(bsp::firmware::u32(osc)==0U&&bsp::firmware::u32(osc+4)==0x319U);
 CHECK(bsp::firmware::oscStatusOK(osc,sizeof(osc)));
 CHECK(!bsp::firmware::oscStatusOK(nullptr,sizeof(osc))&&!bsp::firmware::oscStatusOK(osc,3)&&!bsp::firmware::oscStatusOK(osc,4));
 // Commit mode (acpi_osc_error_check): only invalid UUID (bit 2) fails.
 osc[0]=0x2U;CHECK(bsp::firmware::oscStatusOK(osc,sizeof(osc)));osc[0]=0x8U;CHECK(bsp::firmware::oscStatusOK(osc,sizeof(osc)));
 osc[0]=0x4U;CHECK(!bsp::firmware::oscStatusOK(osc,sizeof(osc)));
 osc[0]=0x11U;CHECK(bsp::firmware::oscStatusOK(osc,sizeof(osc)));
 uint8_t pdc[12]{};bsp::firmware::buildPDCBuffer(0x319U,pdc);
 CHECK(bsp::firmware::u32(pdc)==1U&&bsp::firmware::u32(pdc+4)==1U&&bsp::firmware::u32(pdc+8)==0x319U);
 CHECK(bsp::firmware::ProcessorOSCUUID[0]==0x16&&bsp::firmware::ProcessorOSCUUID[3]==0x40&&bsp::firmware::ProcessorOSCUUID[15]==0x53);
 // A rejected row must leave previously retained states intact, and a later
 // valid row must remain usable (Linux acpi_processor_evaluate_cst).
 bsp::firmware::Candidate retained[bsp::firmware::MaxStates]{};unsigned count=0;
 // Firmware can describe an FFH hint even when this CPU cannot wake from MWAIT with IF clear.
 auto noInterruptBreak=c;
 noInterruptBreak.monitorFlags=1;
 CHECK(!bsp::firmware::appendCST(noInterruptBreak,resource,17,3,10,20,retained,count)&&count==0);
 CHECK(bsp::firmware::appendCST(c,resource,17,3,10,20,retained,count)&&count==1);
 for(unsigned invalid=0;invalid<8;++invalid){Bytes row(resource,resource+17);uint64_t type=3,latency=10,power=20;size_t size=row.size();switch(invalid){case 0:row[3]=1;break;case 1:row[7]=0x30;break;case 2:type=0;break;case 3:type=4;break;case 4:latency=uint64_t(UINT32_MAX)+1;break;case 5:power=uint64_t(UINT32_MAX)+1;break;case 6:size=16;break;case 7:row[5]=1;break;}
  CHECK(!bsp::firmware::appendCST(c,row.data(),size,type,latency,power,retained,count));CHECK(count==1&&retained[0].hint==0x20&&retained[0].latencyUS==10);}
 CHECK(!bsp::firmware::appendCST(c,nullptr,17,3,10,20,retained,count)&&count==1);
 CHECK(bsp::firmware::appendCST(c,resource,17,3,20,30,retained,count)&&count==2&&retained[1].hint==retained[0].hint);
 CHECK(bsp::firmware::selectedBudgetValid(retained,count,0,0x20,50));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,count,1,0x20,50));
 CHECK(bsp::firmware::selectedBudgetValid(retained,count,1,0x20,90));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,count,1,0x20,89));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,count,1,0x60,90));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,count,-1,0x20,90));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,count,2,0x20,90));
 CHECK(!bsp::firmware::selectedBudgetValid(retained,bsp::firmware::MaxStates+1,0,0x20,90));
 retained[1].busMasterCheck=true;CHECK(!bsp::firmware::selectedBudgetValid(retained,count,1,0x20,UINT64_MAX));
 retained[1].busMasterCheck=false;retained[1].valid=false;CHECK(!bsp::firmware::selectedBudgetValid(retained,count,1,0x20,90));
 while(count<bsp::firmware::MaxStates)CHECK(bsp::firmware::appendCST(c,resource,17,3,10,20,retained,count));
 CHECK(!bsp::firmware::appendCST(c,resource,17,3,10,20,retained,count)&&count==bsp::firmware::MaxStates);
 using Choice=bsp::firmware::MappingChoice;using Result=bsp::firmware::MappingResult;
 Choice choice;CHECK(choice.consider(false)==Result::Selected);CHECK(choice.consider(true)==Result::Selected&&!choice.ambiguous);CHECK(choice.consider(false)==Result::Ignored);
 choice={};CHECK(choice.consider(true)==Result::Selected);CHECK(choice.consider(false)==Result::Ignored&&!choice.ambiguous);CHECK(choice.consider(true)==Result::Ambiguous&&choice.ambiguous);CHECK(choice.consider(false)==Result::Ignored&&choice.ambiguous);CHECK(choice.consider(true)==Result::Ambiguous);
 choice={};CHECK(choice.consider(false)==Result::Selected);CHECK(choice.consider(false)==Result::Ambiguous);CHECK(choice.consider(false)==Result::Ambiguous);CHECK(choice.consider(true)==Result::Selected&&!choice.ambiguous);
 bsp::DeepEvidence ev{true,true,true,true,true,true,true};bsp::firmware::Candidate states[2]{};states[0].valid=true;states[0].hint=0x20;states[0].type=3;states[0].latencyUS=10;states[1]=states[0];states[1].hint=0x60;states[1].latencyUS=20;
 CHECK(bsp::firmware::selectDeep(c,states,2,80,ev)==1);CHECK(bsp::firmware::selectDeep(c,states,2,79,ev)==0);CHECK(bsp::firmware::selectDeep(c,states,2,39,ev)==-1);states[1].busMasterCheck=true;CHECK(bsp::firmware::selectDeep(c,states,2,1000,ev)==0);c.mwait=0x20;CHECK(bsp::firmware::selectDeep(c,states,2,1000,ev)==-1);

 c.mwait=0x10002020;states[1].busMasterCheck=false;CHECK(bsp::firmware::selectDeep(c,states,2,80,ev)==1);
 c.features=1U<<2;c.invariantTSC=true;CHECK(bsp::firmware::runtimeC10Qualified(c,states,2));
 c.invariantTSC=false;CHECK(!bsp::firmware::runtimeC10Qualified(c,states,2));c.invariantTSC=true;
 states[1].busMasterCheck=true;CHECK(!bsp::firmware::runtimeC10Qualified(c,states,2));states[1].busMasterCheck=false;
 CHECK(bsp::firmware::selectDeep(c,states,2,40,ev)==0);CHECK(bsp::firmware::selectDeep(c,states,2,39,ev)==-1);
 // Surface Lunar Lake 0xb06d1 _CST rows captured via `ioreg -lw0` on macOS 25G241
 // (BigSurfPowerCPU0..7 and BigSurfPowerCPU<n>CST0..2):
 //   CST0: hint=0x00, acpi_type=1, latency_us=1,    power_mw=1000, bus_master_check=0
 //   CST1: hint=0x21, acpi_type=2, latency_us=127,  power_mw=350,  bus_master_check=0
 //   CST2: hint=0x60, acpi_type=3, latency_us=1048, power_mw=200,  bus_master_check=0
 // Exercises Discovery::probe, appendCST, acceptCST, runMachineIdle, and publishCpuIdleState
 // across startup, mixed timer budgets, XNU setMaxIntDelay caps, runtime standby generations,
 // S0ix suspend/resume generations, and concurrent reader/writer threads on both P and LP-E cores.
 {
  const auto makeFFH=[](uint8_t hint) {
   Bytes reg={0x82,12,0,0x7f,1,2,0,hint,0,0,0,0,0,0,0,0x79,0};
   return reg;
  };
  const auto cst0=makeFFH(0x00),cst1=makeFFH(0x21),cst2=makeFFH(0x60);

  struct SurfaceIdleTransport {
   unsigned cpu {};
   const bsp::IdleLifecycle &lifecycle;
   const bsp::RuntimeDeepAdmission &admission;
   const uint64_t &maxIntDelayNS;
   uint64_t requestedDeadline {bsp::TimerClear};
   uint64_t actualPop {};
   uint64_t postMonitorDeadline {bsp::TimerClear};
   uint64_t postMonitorPop {};
   uint64_t postMonitorMaxIntDelayNS {bsp::firmware::UnsetMaxIntDelayNS};
   bool overridePostMonitorMaxIntDelay {};
   uint64_t startNS {};
   uint64_t endNS {};
   bool pendingIRQ {};
   bool lcpuPresent {true};
   bool halted {};
   unsigned enteredHint {};
   int selected {-1};
   const bsp::firmware::CPUTable *table {};
   bsp::MachineIdleTicket ticket {};
   void bindTicket(const bsp::MachineIdleTicket &t) { ticket=t; }
   bool bindTable(const bsp::firmware::CPUTable &t) {
    table=&t;
    return lcpuPresent;
   }
   uint64_t readMaxIntDelayNS() const {
    return __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE);
   }
   bool interruptsDisabled() { return true; }
   bool lifecycleValid(uint32_t g) {
    return bsp::idleAdmissionValid(
     lifecycle,g,admission,ticket.requiresRuntime,ticket.runtimeToken,ticket.generation);
   }
   void monitor() {}
   bool pending() { return pendingIRQ; }
   void mwait() { mwaitHint(0); }
   void mwaitHint(unsigned h) { enteredHint=h; }
   uint64_t budgetAt(uint64_t nowTime) const {
    return bsp::deadlineBudgetUS(requestedDeadline,actualPop,nowTime);
   }
   bool deepBudgetValid(unsigned hint) {
    const uint64_t budget=bsp::deadlineBudgetUS(postMonitorDeadline,postMonitorPop,startNS);
    const uint64_t cap=overridePostMonitorMaxIntDelay?postMonitorMaxIntDelayNS:readMaxIntDelayNS();
    return bsp::firmware::selectedBudgetValid(
     table->states,table->stateCount,selected,hint,budget,cap);
   }
   void halt() { halted=true; }
   void afterWait(const bsp::MachineIdleTicket &) {}
   uint64_t now() const { return endNS; }
  };

  for(unsigned cluster=0;cluster<2;++cluster) {
   bsp::CPU surfaceCPU {};
   surfaceCPU.seen=true;
   surfaceCPU.apic=cluster==0?0U:64U;
   surfaceCPU.type=cluster==0?0x40U:0x20U;
   surfaceCPU.signature=0xb06d1U;
   surfaceCPU.leaf1c=(1U<<7)|(1U<<3);
   surfaceCPU.leaf1d=1U<<22;
   surfaceCPU.features=0xdf8ff7U; // includes ARAT (bit 2) and HWP (bit 7)
   surfaceCPU.mwait=0x10002020U;
   surfaceCPU.monitorMin=surfaceCPU.monitorMax=64U;
   surfaceCPU.monitorFlags=3U;
   surfaceCPU.invariantTSC=true;
   CHECK(bsp::firmware::processorCapabilities(surfaceCPU)==0x1bbfU);
   CHECK(bsp::c1Supported(surfaceCPU));

   bsp::firmware::Discovery surfaceDiscovery;
   unsigned cstPublished=0;
   surfaceDiscovery.probe([&](bsp::firmware::Inventory &inv) {
    auto &t=inv.tables[cluster];
    t.firmwareMapped=true;
    t.firmwareStatus="validated FFH candidates";
    CHECK(bsp::firmware::appendCST(surfaceCPU,cst0.data(),cst0.size(),1,1,1000,t.states,t.stateCount));
    CHECK(bsp::firmware::appendCST(surfaceCPU,cst1.data(),cst1.size(),2,127,350,t.states,t.stateCount));
    CHECK(bsp::firmware::appendCST(surfaceCPU,cst2.data(),cst2.size(),3,1048,200,t.states,t.stateCount));
    CHECK(t.stateCount==3);
    CHECK(bsp::firmware::acceptCST(surfaceCPU,t,[&]{++cstPublished;}));
    if(bsp::firmware::runtimeC10Qualified(surfaceCPU,t.states,t.stateCount))
     inv.c10Mask=1U<<cluster;
   });
   const auto *inventory=surfaceDiscovery.read();
   CHECK(inventory && cstPublished==1 && inventory->c10Mask==(1U<<cluster));
   const auto &surfaceTable=inventory->tables[cluster];
   CHECK(bsp::firmware::qualifiedDeep(surfaceCPU,surfaceTable)==2);

   // Boot-deep path: capability (qualifiedDeep == 2) stays distinct from request evidence (selectedDeep).
   {
    bsp::IdleLifecycle lifecycle;
    bsp::RuntimeDeepBackend backend;
    bsp::RuntimeDeepAdmission admission;
    bsp::firmware::IdleCounters counters {};
    uint64_t maxIntDelayNS=bsp::firmware::UnsetMaxIntDelayNS;
    uint32_t pinReady=1;
    uint64_t lateLifecycle=0;
    const uint32_t bootGen=lifecycle.generation;

    const auto publish=[&]() {
     return bsp::firmware::publishCpuIdleState(
      surfaceCPU,surfaceTable,counters,lifecycle,admission,true,
      __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE));
    };
    const auto callIdle=[&](uint64_t req,uint64_t pop,uint64_t nowNS,
                            uint64_t postReq,uint64_t postPop,bool irq=false,
                            bool overrideCap=false,uint64_t postCap=bsp::firmware::UnsetMaxIntDelayNS) {
     SurfaceIdleTransport io {cluster,lifecycle,admission,maxIntDelayNS,
                              req,pop,postReq,postPop,postCap,overrideCap,nowNS,nowNS+1000,irq};
     const uint64_t elapsed=bsp::firmware::runMachineIdle(
      io,counters,surfaceCPU,inventory,lifecycle,admission,true,true,nowNS);
     CHECK(elapsed==1000);
     return io;
    };

    // Pre-publication Initializing entry falls back to HLT; selectedDeep stays -1.
    auto prePub=callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0);
    auto pub=publish();
    CHECK(prePub.halted && prePub.selected==-1 && pub.qualifiedDeep==2 && pub.selectedDeep==-1);
    CHECK(pub.idleCalls==1 && pub.hltCalls==1 && pub.mwaitCalls==0 && pub.deepCalls==0);

    // Startup publishes IdleReady: capability is 2, while selectedDeep stays -1 before any deep MWAIT.
    const auto startup=bsp::finishStartupLifecycle(lifecycle,bootGen,true,true,true,true,backend,pinReady);
    CHECK(startup.live && startup.idlePublished);
    pub=publish();
    CHECK(pub.qualifiedDeep==2 && pub.selectedDeep==-1 && pub.deepCalls==0);

    // Short (< 518 us) waits, post-MONITOR timer shrink, and pending-IRQ aborts before any deep entry
    // leave selectedDeep at -1 with zero deep requests.
    auto earlyShort=callIdle(1517000,1517000,1000000,1517000,1517000);
    CHECK(!earlyShort.halted && earlyShort.selected==-1 && earlyShort.enteredHint==0U);
    auto earlyDemote=callIdle(bsp::TimerClear,0,1000000,2500000,2500000);
    CHECK(!earlyDemote.halted && earlyDemote.selected==2 && earlyDemote.enteredHint==0U);
    auto earlyAbort=callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0,true);
    CHECK(!earlyAbort.halted && earlyAbort.selected==2 && earlyAbort.enteredHint==0U);
    pub=publish();
    CHECK(pub.qualifiedDeep==2 && pub.selectedDeep==-1 && pub.deepCalls==0 && pub.mwaitCalls==2);
    CHECK(pub.cstCalls[0]==0 && pub.cstCalls[1]==0 && pub.cstCalls[2]==0);

    // XNU setMaxIntDelay (IOService::requireMaxInterruptDelay): 100 us (100,000 ns) blocks both deep
    // rows even on an untimed CPU; 200 us (200,000 ns) caps untimed selection to CST1 (127 us, 0x21).
    __atomic_store_n(&maxIntDelayNS,UINT64_C(100000),__ATOMIC_RELEASE);
    auto cappedC1=callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0);
    pub=publish();
    CHECK(cappedC1.selected==-1 && cappedC1.enteredHint==0U && pub.selectedDeep==-1 &&
          pub.deepCalls==0 && pub.maxIntDelayNS==100000);

    __atomic_store_n(&maxIntDelayNS,UINT64_C(126999),__ATOMIC_RELEASE);
    CHECK(callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0).selected==-1);

    __atomic_store_n(&maxIntDelayNS,UINT64_C(200000),__ATOMIC_RELEASE);
    auto cappedCst1=callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0);
    pub=publish();
    CHECK(cappedCst1.selected==1 && cappedCst1.enteredHint==0x21U && pub.selectedDeep==1);
    CHECK(pub.deepCalls==1 && pub.cstCalls[1]==1 && pub.cstCalls[2]==0);

    __atomic_store_n(&maxIntDelayNS,UINT64_C(1047999),__ATOMIC_RELEASE);
    CHECK(callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0).selected==1);
    __atomic_store_n(&maxIntDelayNS,UINT64_C(1048000),__ATOMIC_RELEASE);
    auto exactCapCst2=callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0);
    pub=publish();
    CHECK(exactCapCst2.selected==2 && exactCapCst2.enteredHint==0x60U && pub.selectedDeep==2);
    CHECK(pub.deepCalls==3 && pub.cstCalls[1]==2 && pub.cstCalls[2]==1);

    // IOService clearing the last holder passes -1U (UINT32_MAX, UnrestrictedMaxIntDelayNS).
    __atomic_store_n(&maxIntDelayNS,bsp::firmware::UnrestrictedMaxIntDelayNS,__ATOMIC_RELEASE);
    auto clearedCap=callIdle(bsp::TimerClear,0,123456789,bsp::TimerClear,0);
    pub=publish();
    CHECK(clearedCap.selected==2 && clearedCap.enteredHint==0x60U && pub.selectedDeep==2 && pub.cstCalls[2]==2);

    // Exact timer budget boundaries: 4202 us -> CST2 (0x60), 4201..518 us -> CST1 (0x21), < 518 us -> C1.
    CHECK(callIdle(5202000,5202000,1000000,5202000,5202000).enteredHint==0x60U);
    auto belowCst2=callIdle(5201000,5201000,1000000,5201000,5201000);
    CHECK(belowCst2.selected==1 && belowCst2.enteredHint==0x21U && publish().selectedDeep==1);
    CHECK(callIdle(3000000,3000000,1000000,3000000,3000000).enteredHint==0x21U);
    CHECK(callIdle(1518000,1518000,1000000,1518000,1518000).enteredHint==0x21U);

    // Short timer (< 518 us), due timer, post-MONITOR timer shrink, post-MONITOR latency-cap tightening,
    // and pending-IRQ abort keep selectedDeep at 1 without adding deep requests.
    const uint64_t deepBefore=publish().deepCalls;
    CHECK(callIdle(1517000,1517000,1000000,1517000,1517000).enteredHint==0U);
    CHECK(callIdle(3000000,3000000,3000000,3000000,3000000).enteredHint==0U);
    CHECK(callIdle(bsp::TimerClear,0,1000000,2500000,2500000).enteredHint==0U);
    CHECK(callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0,false,true,100000).enteredHint==0U);
    CHECK(callIdle(bsp::TimerClear,0,1000000,bsp::TimerClear,0,true).enteredHint==0U);
    pub=publish();
    CHECK(pub.selectedDeep==1 && pub.deepCalls==deepBefore && pub.cstCalls[1]+pub.cstCalls[2]==pub.deepCalls);

    // S0ix suspend/resume advances lifecycle.generation and retires the pre-sleep selection until
    // a post-resume deep MWAIT completes.
    CHECK(callIdle(bsp::TimerClear,0,2000000,bsp::TimerClear,0).enteredHint==0x60U);
    CHECK(publish().selectedDeep==2);
    CHECK(lifecycle.suspend());
    pub=publish();
    CHECK(!pub.lifecycleRunning && pub.selectedDeep==-1);
    CHECK(lifecycle.resume());
    pub=publish();
    CHECK(pub.lifecycleRunning && pub.lifecycleGeneration==bootGen+1 && pub.selectedDeep==-1);
    CHECK(callIdle(bsp::TimerClear,0,3000000,bsp::TimerClear,0).enteredHint==0x60U);
    CHECK(publish().selectedDeep==2);

    // Entering an active standby interval on a boot-deep system scopes selectedDeep to that interval's
    // runtime_deep_generation, and closing standby retires it until ordinary boot-deep enters again.
    const uint32_t resumedGen=lifecycle.generation;
    bsp::RuntimeDeepBackend resumedBackend;
    CHECK(resumedBackend.publish(true,true,true));
    CHECK(admission.arm(resumedGen,resumedGen,lifecycle.valid(resumedGen)));
    CHECK(admission.activate(resumedGen,resumedGen,lifecycle.valid(resumedGen)));
    CHECK(publish().selectedDeep==-1);
    CHECK(callIdle(bsp::TimerClear,0,4000000,bsp::TimerClear,0).enteredHint==0x60U);
    CHECK(publish().selectedDeep==2);
    CHECK(admission.beginClose() && admission.finishClose(false));
    CHECK(publish().selectedDeep==-1);
    CHECK(callIdle(bsp::TimerClear,0,5000000,bsp::TimerClear,0).enteredHint==0x60U);
    CHECK(publish().selectedDeep==2);

    bsp::invalidateIdleLifecycle(lifecycle,resumedBackend,admission,pinReady,lateLifecycle);
    pub=publish();
    CHECK(!pub.lifecycleRunning && pub.selectedDeep==-1);
   }

   // Runtime-only boot (-bsp-c1 without -bsp-deep): closing standby and activating a new interval
   // advances runtime_deep_generation and starts with selectedDeep == -1 until a deep entry completes
   // in the new interval.
   {
    bsp::IdleLifecycle lifecycle;
    bsp::RuntimeDeepBackend backend;
    bsp::RuntimeDeepAdmission admission;
    bsp::firmware::IdleCounters counters {};
    uint64_t maxIntDelayNS=bsp::firmware::UnsetMaxIntDelayNS;
    uint32_t pinReady=1;
    const uint32_t bootGen=lifecycle.generation;
    const auto startup=bsp::finishStartupLifecycle(lifecycle,bootGen,true,true,true,true,backend,pinReady);
    CHECK(startup.live && startup.idlePublished && startup.backendPublished);

    const auto publishRuntime=[&]() {
     return bsp::firmware::publishCpuIdleState(
      surfaceCPU,surfaceTable,counters,lifecycle,admission,false,
      __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE));
    };
    const auto callRuntimeIdle=[&](uint64_t req,uint64_t pop,uint64_t nowNS) {
     SurfaceIdleTransport io {cluster,lifecycle,admission,maxIntDelayNS,
                              req,pop,req,pop,bsp::firmware::UnsetMaxIntDelayNS,false,nowNS,nowNS+500};
     bsp::firmware::runMachineIdle(
      io,counters,surfaceCPU,inventory,lifecycle,admission,true,false,nowNS);
     return io;
    };

    // Outside standby: C1 MWAIT only, selectedDeep == -1, qualifiedDeep == 2.
    CHECK(callRuntimeIdle(bsp::TimerClear,0,1000000).enteredHint==0U);
    auto pub=publishRuntime();
    CHECK(pub.qualifiedDeep==2 && pub.selectedDeep==-1 && pub.mwaitCalls==1 && pub.deepCalls==0);

    // Interval 1 (runtime generation 3): starts at -1, enters CST2 (2), then closes to Armed.
    CHECK(admission.arm(bootGen,bootGen,lifecycle.valid(bootGen)));
    CHECK(publishRuntime().selectedDeep==-1);
    CHECK(admission.activate(bootGen,bootGen,lifecycle.valid(bootGen)));
    const uint64_t firstGen=admission.currentGeneration();
    CHECK(publishRuntime().selectedDeep==-1);
    CHECK(callRuntimeIdle(bsp::TimerClear,0,2000000).enteredHint==0x60U);
    pub=publishRuntime();
    CHECK(pub.selectedDeep==2 && pub.runtimeGeneration==firstGen && pub.deepCalls==1 && pub.cstCalls[2]==1);
    CHECK(admission.beginClose() && admission.finishClose(false));
    CHECK(publishRuntime().selectedDeep==-1);

    // Interval 2 (runtime generation 5) with zero entries in the new interval: must report -1,
    // while preserving historical deepCalls and cstCalls[2].
    CHECK(admission.activate(bootGen,bootGen,lifecycle.valid(bootGen)));
    const uint64_t secondGen=admission.currentGeneration();
    pub=publishRuntime();
    CHECK(secondGen!=firstGen && pub.runtimeGeneration==secondGen && pub.selectedDeep==-1);
    CHECK(pub.deepCalls==1 && pub.cstCalls[2]==1 && pub.cstCalls[1]==0);

    // A CST1 entry in interval 2 publishes selectedDeep == 1 for generation 5.
    CHECK(callRuntimeIdle(3000000,3000000,1000000).enteredHint==0x21U);
    pub=publishRuntime();
    CHECK(pub.selectedDeep==1 && pub.deepCalls==2 && pub.cstCalls[1]==1 && pub.cstCalls[2]==1);
    CHECK(admission.beginClose() && admission.finishClose(true));
    CHECK(publishRuntime().selectedDeep==-1);
   }
  }

  // Concurrent TSan/ASan stress across runMachineIdle, RuntimeDeepAdmission close/re-activate,
  // setMaxIntDelay updates, IdleLifecycle suspend/resume/invalidation, and publishCpuIdleState.
  {
   bsp::CPU cpu {};
   cpu.seen=true;cpu.apic=0;cpu.type=0x40;cpu.signature=0xb06d1;
   cpu.leaf1c=(1U<<7)|(1U<<3);cpu.leaf1d=1U<<22;cpu.features=0xdf8ff7U;
   cpu.mwait=0x10002020U;cpu.monitorMin=cpu.monitorMax=64U;cpu.monitorFlags=3U;cpu.invariantTSC=true;
   bsp::firmware::Discovery concDiscovery;
   concDiscovery.probe([&](bsp::firmware::Inventory &inv) {
    auto &t=inv.tables[0];t.firmwareMapped=true;
    bsp::firmware::appendCST(cpu,cst0.data(),cst0.size(),1,1,1000,t.states,t.stateCount);
    bsp::firmware::appendCST(cpu,cst1.data(),cst1.size(),2,127,350,t.states,t.stateCount);
    bsp::firmware::appendCST(cpu,cst2.data(),cst2.size(),3,1048,200,t.states,t.stateCount);
    bsp::firmware::acceptCST(cpu,t,[]{});
    inv.c10Mask=1U;
   });
   const auto *inv=concDiscovery.read();

   for(unsigned mode=0;mode<2;++mode) {
    const bool bootDeep=(mode==1);
    bsp::IdleLifecycle lifecycle;
    bsp::RuntimeDeepBackend backend;
    bsp::RuntimeDeepAdmission admission;
    bsp::firmware::IdleCounters counters {};
    uint64_t maxIntDelayNS=bsp::firmware::UnsetMaxIntDelayNS;
    uint32_t pinReady=1;
    uint64_t lateLifecycle=0;
    uint32_t done=0;
    const uint32_t bootGen=lifecycle.generation;
    const auto startup=bsp::finishStartupLifecycle(lifecycle,bootGen,true,true,true,true,backend,pinReady);
    CHECK(startup.live && startup.idlePublished && startup.backendPublished);

    bool writerOK=true,readerOK=true;
    unsigned publishedSnapshots=0,sawSelected=0;

    std::thread idleWorker([&]{
     for(unsigned step=0;!__atomic_load_n(&done,__ATOMIC_ACQUIRE);++step) {
      const uint64_t nowNS=1000000ULL+uint64_t(step)*100ULL;
      uint64_t req=bsp::TimerClear,pop=0;
      if((step%4)==1){req=nowNS+2000000ULL;pop=req;}
      else if((step%4)==2){req=nowNS+200000ULL;pop=req;}
      const bool irq=(step%7)==6;
      SurfaceIdleTransport io {0,lifecycle,admission,maxIntDelayNS,
                               req,pop,req,pop,bsp::firmware::UnsetMaxIntDelayNS,false,nowNS,nowNS+50,irq};
      const uint64_t elapsed=bsp::firmware::runMachineIdle(
       io,counters,cpu,inv,lifecycle,admission,true,bootDeep,nowNS);
      if(elapsed!=50)writerOK=false;
     }
    });

    std::thread gateController([&]{
     for(unsigned cycle=0;cycle<120;++cycle) {
      const uint64_t caps[4]={bsp::firmware::UnsetMaxIntDelayNS,200000ULL,100000ULL,bsp::firmware::UnrestrictedMaxIntDelayNS};
      __atomic_store_n(&maxIntDelayNS,caps[cycle%4],__ATOMIC_RELEASE);
      if(!bootDeep) {
       const uint32_t g=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
       if(admission.arm(g,g,lifecycle.valid(g)) && admission.activate(g,g,lifecycle.valid(g))) {
        std::this_thread::yield();
        admission.beginClose();
        while(admission.inFlightCount())std::this_thread::yield();
        admission.finishClose(true);
       }
      } else if((cycle%8)==7) {
       if(lifecycle.suspend()) {
        std::this_thread::yield();
        lifecycle.resume();
       }
      } else {
       std::this_thread::yield();
      }
     }
     bsp::invalidateIdleLifecycle(lifecycle,backend,admission,pinReady,lateLifecycle);
     __atomic_store_n(&done,1U,__ATOMIC_RELEASE);
    });

    std::thread publisher([&]{
     while(!__atomic_load_n(&done,__ATOMIC_ACQUIRE)) {
      const auto pub=bsp::firmware::publishCpuIdleState(
       cpu,inv->tables[0],counters,lifecycle,admission,bootDeep,
       __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE));
      ++publishedSnapshots;
      if(pub.qualifiedDeep!=2)readerOK=false;
      if(!pub.lifecycleRunning && pub.selectedDeep!=-1)readerOK=false;
      if(pub.selectedDeep>=0) {
       ++sawSelected;
       if(!pub.snapshotConsistent || pub.lifecycleState!=bsp::IdleLifecycle::IdleReady)readerOK=false;
       if(pub.selectedDeep<1 || pub.selectedDeep>2)readerOK=false;
       if(pub.deepCalls==0 || pub.cstCalls[pub.selectedDeep]==0)readerOK=false;
       if(!bootDeep && pub.runtimeState!=bsp::RuntimeDeepAdmission::Active)readerOK=false;
      }
     }
    });

    gateController.join();
    idleWorker.join();
    publisher.join();
    const auto finalPub=bsp::firmware::publishCpuIdleState(
     cpu,inv->tables[0],counters,lifecycle,admission,bootDeep,
     __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE));
    CHECK(writerOK && readerOK && publishedSnapshots>0);
    CHECK(!finalPub.lifecycleRunning && finalPub.selectedDeep==-1);
    CHECK(finalPub.cstCalls[0]==0 && finalPub.cstCalls[1]+finalPub.cstCalls[2]==finalPub.deepCalls);
    (void)sawSelected;
   }
  }
 }
 // Firmware order defines depth, including repeated hints and decreasing numeric encodings.
 states[0].hint=0x20;states[0].latencyUS=20;states[1].hint=0x20;states[1].latencyUS=10;
 CHECK(bsp::firmware::selectDeep(c,states,2,100,ev)==1);
 states[0].latencyUS=10;states[1].latencyUS=20;
 CHECK(bsp::firmware::selectDeep(c,states,2,100,ev)==1);
 CHECK(bsp::firmware::selectDeep(c,states,2,79,ev)==0);
 states[0].hint=0x60;
 CHECK(bsp::firmware::selectDeep(c,states,2,100,ev)==1);
 CHECK(!bsp::firmware::runtimeC10Qualified(c,states,2));
 states[0].hint=0x20;states[1].hint=0x60;
 CHECK(bsp::firmware::selectDeep(c,states,0,1000,ev)==-1);CHECK(bsp::firmware::selectDeep(c,states,bsp::firmware::MaxStates+1,1000,ev)==-1);
 states[0].latencyUS=UINT32_MAX;states[1].valid=false;CHECK(bsp::firmware::selectDeep(c,states,2,UINT32_MAX,ev)==-1);CHECK(bsp::firmware::selectDeep(c,states,2,uint64_t(UINT32_MAX)*4,ev)==0);
 // A failed capability negotiation can leave only C1 FFH and SystemIO deep rows.
 // The source device is marked only if the same selector used by MachineIdle can enter a deep row.
 bsp::firmware::CPUTable table;
 Bytes shallow(resource,resource+17);shallow[7]=0;
 Bytes systemIO(resource,resource+17);systemIO[3]=1;
 unsigned publications=0;
 auto publish=[&]{++publications;};
 CHECK(bsp::firmware::appendCST(c,shallow.data(),17,1,1,0,table.states,table.stateCount));
 CHECK(!bsp::firmware::appendCST(c,systemIO.data(),17,3,20,0,table.states,table.stateCount));
 CHECK(!bsp::firmware::acceptCST(c,table,publish)&&table.stateCount==0&&publications==0);
 for(unsigned variant=0;variant<5;++variant) {
  auto cpu=c;
  Bytes row(resource,resource+17);
  unsigned latency=20;
  switch(variant) {
   case 0: row[6]=2;break; // Bus-master coordination required.
   case 1: latency=0;break;
   case 2: row[7]=0;break;
   case 3: cpu.features=0;break; // Local APIC timer can stop in deep idle.
   case 4: cpu.invariantTSC=false;break;
  }
  CHECK(bsp::firmware::appendCST(cpu,row.data(),17,3,latency,0,table.states,table.stateCount));
  CHECK(!bsp::firmware::acceptCST(cpu,table,publish)&&table.stateCount==0&&publications==0);
 }
 CHECK(!bsp::firmware::appendCST(c,systemIO.data(),17,3,20,0,table.states,table.stateCount));
 CHECK(bsp::firmware::appendCST(c,resource,17,2,20,0,table.states,table.stateCount));
 CHECK(bsp::firmware::acceptCST(c,table,publish)&&table.stateCount==1&&publications==1);

 // A telemetry reader runs while AML has returned only the first CPU. A later arm reuses the result.
 bsp::firmware::Discovery discovery;
 unsigned probes=0;
 auto inspect=[&](bsp::firmware::Inventory &inventory) {
  ++probes;
  inventory.tables[0]=table;
  std::thread reader([&]{CHECK(discovery.read()==nullptr);});
  reader.join();
  inventory.tables[1]=table;
 };
 discovery.probe(inspect);
 auto result=discovery.read();
 CHECK(result && result->tables[0].stateCount==1 && result->tables[1].stateCount==1);
 CHECK(&discovery.probe(inspect)==result && probes==1 && result->c10Mask==0);
 std::printf("FirmwareTests: PASS checks=%u synthetic fixtures\n",checks);
}
