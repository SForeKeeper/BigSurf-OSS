// SPDX-License-Identifier: GPL-2.0-or-later
#include "../IdlePolicy.hpp"
#include <cassert>
#include <cstdio>
#include <string>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
struct Fake {
 std::string events;bool if0=true,pendingIRQ=false,valid=true,budget=true;unsigned inject=0,invalidate=0,staleBudget=0,calls=0,hint=999;
 bsp::IdleLifecycle *lifecycle=nullptr;
 void event(char e){events+=e;++calls;if(calls==inject)pendingIRQ=true;if(calls==invalidate){if(lifecycle)lifecycle->invalidate();else valid=false;}if(calls==staleBudget)budget=false;}
 bool interruptsDisabled(){event('I');return if0;}
 bool lifecycleValid(uint32_t g){event('L');if(lifecycle)return lifecycle->valid(g);assert(g==4);return valid;}
 void halt(){event('H');assert(if0);}
 void monitor(){event('M');assert(if0);}
 bool pending(){event('P');return pendingIRQ;}
 void mwait(){event('W');assert(if0);}
 bool deepBudgetValid(unsigned h){assert(h==0x20);event('B');return budget;}
 void mwaitHint(unsigned h){hint=h;event('W');assert(if0);}
};
int main(){
 const unsigned yes[]={0,1,0x20,0x21,0x60};for(auto h:yes)CHECK(bsp::mwaitHint(0x10002020,h));
 const unsigned no[]={2,15,0x10,0x1f,0x22,0x2f,0x30,0x40,0x50,0x61,0x6f,0x70,0xff,0x100,UINT32_MAX};for(auto h:no)CHECK(!bsp::mwaitHint(0x10002020,h));
 CHECK(bsp::mwaitHint(0x10,0)&&!bsp::mwaitHint(0x10,1));CHECK(bsp::mwaitHint(0xf0000000,0x6e)&&!bsp::mwaitHint(0xf0000000,0x6f));
 bsp::CPU c;c.seen=true;c.leaf1c=8;c.monitorFlags=3;c.monitorMin=c.monitorMax=64;c.mwait=0x10002020;CHECK(bsp::c1Supported(c));
 for(unsigned i=0;i<7;++i){auto x=c;switch(i){case 0:x.seen=false;break;case 1:x.leaf1c=0;break;case 2:x.monitorFlags=1;break;case 3:x.monitorFlags=2;break;case 4:x.monitorMin=0;break;case 5:x.monitorMin=65;break;case 6:x.monitorMax=128;break;}CHECK(!bsp::c1Supported(x));}
 bsp::DeepEvidence e{true,true,true,true,true,true,true};CHECK(bsp::deepEligible(c,0x20,150,50,100,e));CHECK(!bsp::deepEligible(c,0x20,149,50,100,e));CHECK(!bsp::deepEligible(c,0x20,150,151,0,e));CHECK(!bsp::deepEligible(c,0x20,UINT64_MAX,UINT64_MAX,1,e));
 for(unsigned i=0;i<7;++i){auto x=e;switch(i){case 0:x.firmware=false;break;case 1:x.mapped=false;break;case 2:x.busMasterSafe=false;break;case 3:x.arat=false;break;case 4:x.deadline=false;break;case 5:x.tlb=false;break;case 6:x.lifecycle=false;break;}CHECK(!bsp::deepEligible(c,0x20,1000,10,30,x));}
 Fake f;CHECK(bsp::idleOnce(f,true,4));CHECK(f.events=="ILMPLW"&&f.if0);f={};f.if0=false;CHECK(!bsp::idleOnce(f,true,4)&&f.events=="I");f={};CHECK(!bsp::idleOnce(f,false,4)&&f.events=="IH");f={};f.valid=false;CHECK(!bsp::idleOnce(f,true,4)&&f.events=="ILH");
 for(unsigned when=1;when<=4;++when){f={};f.inject=when;CHECK(!bsp::idleOnce(f,true,4));CHECK(f.events.find('W')==std::string::npos&&f.if0);}
 // A late interrupt after pending() must still let MWAIT return: the fake records
 // the requested sequence; hardware interrupt-break behavior is outside host scope.
 f={};f.inject=5;CHECK(bsp::idleOnce(f,true,4));CHECK(f.pendingIRQ&&f.events=="ILMPLW"&&f.if0);
 f={};CHECK(bsp::idleHintOnce(f,true,4,0x20)&&f.hint==0x20&&f.events=="ILMPLBLW");f={};f.budget=false;CHECK(bsp::idleHintOnce(f,true,4,0x20)&&f.hint==0);f={};CHECK(bsp::idleHintOnce(f,true,4,0)&&f.hint==0&&f.events=="ILMPLLW");
 CHECK(bsp::deadlineBudgetUS(6000,5000,1000)==4);CHECK(bsp::deadlineBudgetUS(5000,6000,1000)==4);CHECK(bsp::deadlineBudgetUS(1000,5000,1000)==0);CHECK(bsp::deadlineBudgetUS(0,5000,1)==0);CHECK(bsp::deadlineBudgetUS(UINT64_MAX,5000,1)==0);CHECK(bsp::deadlineBudgetUS(5000,UINT64_MAX,1)==0);

 // Actual production transactions: invalidate at each observable boundary.
 for(unsigned when=2;when<=5;++when){f={};f.invalidate=when;CHECK(!bsp::idleHintOnce(f,true,4,0x20));CHECK(f.events.find('W')==std::string::npos&&f.if0);}
 f={};f.invalidate=6;CHECK(!bsp::idleHintOnce(f,true,4,0x20));CHECK(f.events=="ILMPLBL");
 f={};f.invalidate=7;CHECK(!bsp::idleHintOnce(f,true,4,0x20));CHECK(f.events=="ILMPLBL");
 f={};f.staleBudget=3;CHECK(bsp::idleHintOnce(f,true,4,0x20)&&f.hint==0&&f.events=="ILMPLBLW");
 f={};f.staleBudget=6;CHECK(bsp::idleHintOnce(f,true,4,0x20)&&f.hint==0&&f.events=="ILMPLBLW");
 for(unsigned when=1;when<=4;++when){f={};f.inject=when;CHECK(!bsp::idleHintOnce(f,true,4,0x20));CHECK(f.events.find('W')==std::string::npos);}
 f={};f.inject=7;CHECK(bsp::idleHintOnce(f,true,4,0x20)&&f.pendingIRQ&&f.hint==0x20);
 CHECK(bsp::deadlineBudgetUS(5000,0,1)==0);CHECK(bsp::deadlineBudgetUS(500,5000,1000)==0);CHECK(bsp::deadlineBudgetUS(5000,500,1000)==0);
 CHECK(bsp::deadlineBudgetUS(1999,5000,1000)==0);CHECK(bsp::deadlineBudgetUS(2000,5000,1000)==1);
 CHECK(bsp::deadlineBudgetUS(UINT64_MAX-1,UINT64_MAX-2,1)==(UINT64_MAX-3)/1000);
 CHECK(bsp::deadlineBudgetUS(UINT64_MAX-1,UINT64_MAX-2,UINT64_MAX-3)==0);
 CHECK(bsp::deadlineBudgetUS(UINT64_MAX-1,UINT64_MAX-2,UINT64_MAX-1)==0);
 // A CPU with no timer armed: XNU's setPop(EndOfAllTime) records rtcDeadline=EndOfAllTime and rtcPop=0.
 CHECK(bsp::deadlineBudgetUS(bsp::TimerClear,0,1)==bsp::UntimedBudgetUS);
 // dispatch is live while startup is unfinished. All three PM callbacks
 // share invalidate(); a later successful startup must not revive that lifecycle.
 for(unsigned hint: {0U,0x20U}) {
  bsp::IdleLifecycle lifecycle;
  const uint32_t before=lifecycle.generation;
  CHECK(lifecycle.active==bsp::IdleLifecycle::Initializing&&!lifecycle.valid(before));
  lifecycle.invalidate(); // timerSave / timerRestore / allOff after publication
  CHECK(lifecycle.generation==before+1&&lifecycle.active==bsp::IdleLifecycle::Invalid);
  CHECK(!lifecycle.publishIdle()); // successful startup finishes after invalidation
  CHECK(!lifecycle.valid(before)&&!lifecycle.valid(lifecycle.generation));
  f={};f.lifecycle=&lifecycle;
  CHECK(!bsp::idleOnce(f,true,lifecycle.generation)&&f.events=="ILH");
  f={};f.lifecycle=&lifecycle;
  CHECK(!bsp::idleHintOnce(f,true,lifecycle.generation,hint)&&f.events=="ILH");
  lifecycle.invalidate(); // repeated save/restore cannot reopen admission either
  CHECK(lifecycle.generation==before+2&&!lifecycle.publishIdle());

  bsp::IdleLifecycle ready;
  CHECK(ready.publishIdle()&&ready.valid(ready.generation));
  f={};f.lifecycle=&ready;
  CHECK(bsp::idleHintOnce(f,true,ready.generation,hint)&&f.hint==hint);
  const uint32_t admitted=ready.generation;
  ready.invalidate(); // the opposite atomic order: startup wins, then PM invalidates
  CHECK(!ready.valid(admitted)&&!ready.valid(ready.generation)&&!ready.publishIdle());
  f={};f.lifecycle=&ready;
  CHECK(!bsp::idleHintOnce(f,true,ready.generation,hint)&&f.events=="ILH");
 }
 // Exercise the real lifecycle invalidator at the existing idle-entry boundaries;
 // keep the production sequence and its check/operation counts unchanged.
 for(unsigned when=2;when<=7;++when) {
  bsp::IdleLifecycle lifecycle;CHECK(lifecycle.publishIdle());
  const uint32_t admitted=lifecycle.generation;
  f={};f.lifecycle=&lifecycle;f.invalidate=when;
  CHECK(!bsp::idleHintOnce(f,true,admitted,0x20));
  CHECK(f.events.find('W')==std::string::npos&&!lifecycle.valid(admitted));
  CHECK(!lifecycle.publishIdle());
 }
 // No idle boot opt-in leaves runtime admission unavailable; the immutable dispatch decision is made at startup.
 {
  CHECK(!bsp::runtimeIdleOptIn(false,false));CHECK(bsp::runtimeIdleOptIn(true,false));CHECK(bsp::runtimeIdleOptIn(false,true));
  CHECK(std::string(bsp::RuntimeIdleAbsent)=="unavailable: idle opt-in absent");
  bsp::RuntimeDeepBackend backend;CHECK(!backend.ready());
  CHECK(!backend.publish(true,false,true)&&!backend.publish(true,true,false)&&!backend.publish(false,true,true));
  CHECK(!backend.ready()&&!backend.permits(3,3,true));
  CHECK(backend.publish(true,true,true)&&backend.ready()&&backend.permits(3,3,true));
  CHECK(!backend.permits(3,4,true)&&!backend.permits(3,3,false));backend.revoke();
  CHECK(!backend.ready()&&!backend.publish(true,true,true));
  bsp::RuntimeDeepAdmission gate;CHECK(gate.current()==bsp::RuntimeDeepAdmission::Disarmed&&gate.inFlightCount()==0);
 }
 // Arm and activation bind to one live lifecycle generation. A changed or invalid lifecycle cannot publish admission.
 {
  bsp::RuntimeDeepAdmission gate;
  CHECK(!gate.arm(7,8,true)&&!gate.arm(7,7,false));
  CHECK(gate.arm(7,7,true)&&gate.current()==bsp::RuntimeDeepAdmission::Armed&&gate.boundLifecycle()==7);
  CHECK(!gate.activate(7,8,true)&&!gate.activate(7,7,false));
  CHECK(gate.beginClose()&&gate.finishClose(true)&&gate.current()==bsp::RuntimeDeepAdmission::Disarmed);
  bsp::IdleLifecycle lifecycle;CHECK(lifecycle.publishIdle());const uint32_t admitted=lifecycle.generation;
  CHECK(gate.arm(admitted,admitted,lifecycle.valid(admitted)));lifecycle.invalidate();
  CHECK(!lifecycle.valid(admitted)&&gate.beginClose()&&gate.finishClose(true));
  CHECK(gate.current()==bsp::RuntimeDeepAdmission::Disarmed&&gate.boundLifecycle()==0);
 }
 // Callback entry is two-phase: close can win before commit, and an admitted callback remains counted until leave.
 {
  bsp::RuntimeDeepAdmission gate;CHECK(gate.arm(9,9,true)&&gate.activate(9,9,true));
  const uint64_t first=gate.currentGeneration();auto entry=gate.beginEntry(9);
  CHECK(entry.counted&&gate.inFlightCount()==1&&gate.commitEntry(entry)&&gate.valid(first,9));
  CHECK(gate.beginClose()&&!gate.valid(first,9)&&gate.inFlightCount()==1);
  auto after=gate.beginEntry(9);CHECK(!after.counted&&!gate.commitEntry(after));
  CHECK(!gate.finishClose(false)&&gate.drainFailureCount()==1);
  gate.leave(entry);CHECK(gate.inFlightCount()==0&&gate.finishClose(false));
  CHECK(gate.current()==bsp::RuntimeDeepAdmission::Armed&&gate.entryAfterCloseCount()==0);
  CHECK(gate.activate(9,9,true)&&gate.currentGeneration()!=first);
  auto paused=gate.beginEntry(9);CHECK(paused.counted&&gate.beginClose());
  CHECK(!gate.commitEntry(paused)&&gate.inFlightCount()==0&&gate.entryAfterCloseCount()==0);
  CHECK(gate.finishClose(true)&&gate.current()==bsp::RuntimeDeepAdmission::Disarmed);
 }
 // Will-sleep quiesce: ends a live lifecycle once, stops local sampling, later publication refused.
 {
  bsp::IdleLifecycle idle;CHECK(idle.publishIdle());const auto first=idle.generation;
  CHECK(idle.suspend()&&idle.sleeping()&&!idle.running()&&!idle.valid(first));
  CHECK(!idle.suspend()&&idle.generation==first+1);
  CHECK(idle.resume()&&idle.running()&&idle.valid(first+1)&&!idle.valid(first));
  CHECK(!idle.resume()&&idle.suspend());
  idle.invalidate();CHECK(!idle.resume()&&!idle.running());
  bsp::IdleLifecycle initializing;CHECK(initializing.suspend()&&initializing.resume()&&initializing.running());
  CHECK(!initializing.valid(initializing.generation));
 }
 {
  bsp::IdleLifecycle lifecycle;CHECK(lifecycle.publishIdle());
  const uint32_t admitted=lifecycle.generation;uint32_t sampling=1;
  CHECK(bsp::quiesceForSleep(lifecycle,sampling));
  CHECK(sampling==0&&!lifecycle.valid(admitted)&&lifecycle.active==bsp::IdleLifecycle::Invalid);
  CHECK(lifecycle.generation==admitted+1&&!lifecycle.publishIdle());
  sampling=1;CHECK(!bsp::quiesceForSleep(lifecycle,sampling));
  CHECK(sampling==0&&lifecycle.generation==admitted+1);
  bsp::IdleLifecycle starting;uint32_t off=0;            // sleep during the 5 s startup window
  CHECK(bsp::quiesceForSleep(starting,off)&&!starting.publishIdle());
 }
 // Dispatch publication -> XNU PM sleep/wake callback (pmTimerSave, pmMarkAllCPUsOff, pmTimerRestore) ->
 // initialize() startup completion -> machineIdle entry: once XNU's acpi_sleep_kernel invalidates
 // the lifecycle during the 5 s startup completion window, finishStartupLifecycle keeps MWAIT and runtime
 // C10 closed, clears pin readiness, and executeMachineIdle falls back to HLT on both -bsp-c1 and -bsp-deep.
 for(unsigned callbackKind=0;callbackKind<3;++callbackKind) {
  for(unsigned mode=0;mode<3;++mode) {
   const bool bootC1=mode==0,bootDeep=mode==1,idleOptIn=bootC1||bootDeep;
   bsp::IdleLifecycle lifecycle;
   bsp::RuntimeDeepBackend backend;
   bsp::RuntimeDeepAdmission admission;
   uint32_t pinReady=1;
   uint64_t lateLifecycle=0;
   const uint32_t bootGeneration=lifecycle.generation;

   // Dispatch is live while initialize() is still completing; inject the PM callback(s).
   auto pmInvalidate=[&]{bsp::invalidateIdleLifecycle(lifecycle,backend,admission,pinReady,lateLifecycle);};
   pmInvalidate(); // timerSave (0), timerRestore (1), or allOff (2)
   if(callbackKind==1){pmInvalidate();}                     // save -> restore
   else if(callbackKind==2){pmInvalidate();pmInvalidate();} // save -> allOff -> restore

   const auto startup=bsp::finishStartupLifecycle(
    lifecycle,bootGeneration,true,idleOptIn,true,true,backend,pinReady);
   CHECK(!startup.live&&!startup.idlePublished&&!startup.backendPublished);
   CHECK(pinReady==0&&!backend.ready()&&!lifecycle.running()&&lifecycle.active==bsp::IdleLifecycle::Invalid);
   CHECK(admission.current()==bsp::RuntimeDeepAdmission::Disarmed&&admission.boundLifecycle()==0);

   // Subsequent XNU machine_idle entry on an online CPU refuses MWAIT and executes contiguous sti;hlt;cli.
   struct ProductionIdleIO {
    const bsp::IdleLifecycle &lifecycle;
    const bsp::RuntimeDeepAdmission &admission;
    bsp::MachineIdleTicket ticket;
    std::string events;
    bool halted=false;
    unsigned enteredHint=999;
    bool interruptsDisabled(){events+='I';return true;}
    bool lifecycleValid(uint32_t g){
     events+='L';
     return bsp::idleAdmissionValid(lifecycle,g,admission,ticket.requiresRuntime,ticket.runtimeToken,ticket.generation);
    }
    void monitor(){events+='M';}
    bool pending(){events+='P';return false;}
    void mwait(){enteredHint=0;events+='W';}
    bool deepBudgetValid(unsigned){events+='B';return true;}
    void mwaitHint(unsigned h){enteredHint=h;events+='W';}
    void halt(){halted=true;events+='H';}
   };
   auto ticket=bsp::beginMachineIdle(lifecycle,admission,bootDeep);
   CHECK(!ticket.runtimeDeep&&!ticket.runtimeEntry.counted);
   ProductionIdleIO io{lifecycle,admission,ticket,{},false,999};
   const bool used=bsp::executeMachineIdle(io,ticket,bootC1,true,bootDeep?0x60U:0U);
   admission.leave(ticket.runtimeEntry);
   CHECK(!used&&io.halted&&io.enteredHint==999);
   CHECK(io.events==(idleOptIn?"ILH":"H")&&io.events.find('W')==std::string::npos);
  }
 }
 // Emergency PM invalidation when root-domain will-sleep did not close RuntimeDeepAdmission first:
 // acpi_sleep_kernel runs pmTimerSave/pmMarkAllCPUsOff/pmTimerRestore with APs offline and LAPIC off,
 // so invalidateIdleLifecycle disarms Armed/Active admission without an all-CPU rendezvous, and drains
 // to Disarmed on the last leave() if a live non-sleep fault invalidated while a CPU was mid-callback.
 {
  bsp::IdleLifecycle lifecycle;
  bsp::RuntimeDeepBackend backend;
  bsp::RuntimeDeepAdmission admission;
  uint32_t pinReady=1;
  uint64_t lateLifecycle=0;
  const uint32_t bootGeneration=lifecycle.generation;
  const auto startup=bsp::finishStartupLifecycle(
   lifecycle,bootGeneration,true,true,true,true,backend,pinReady);
  CHECK(startup.live&&startup.idlePublished&&startup.backendPublished&&pinReady==1);
  CHECK(admission.arm(bootGeneration,bootGeneration,lifecycle.valid(bootGeneration)));
  CHECK(admission.activate(bootGeneration,bootGeneration,lifecycle.valid(bootGeneration)));

  // Case 1: acpi_sleep_kernel with APs already off (0 in-flight callbacks) -> immediate Disarmed.
  bsp::invalidateIdleLifecycle(lifecycle,backend,admission,pinReady,lateLifecycle);
  CHECK(lateLifecycle==1&&pinReady==0&&!backend.ready());
  CHECK(admission.current()==bsp::RuntimeDeepAdmission::Disarmed&&admission.boundLifecycle()==0&&admission.inFlightCount()==0);
  CHECK(!admission.arm(lifecycle.generation,lifecycle.generation,true));

  // Case 2: runtime fault invalidates while another CPU holds an admitted MachineIdle ticket.
  bsp::IdleLifecycle liveLifecycle;
  bsp::RuntimeDeepBackend liveBackend;
  bsp::RuntimeDeepAdmission liveAdmission;
  uint32_t livePin=1;
  uint64_t liveLate=0;
  const uint32_t gen=liveLifecycle.generation;
  CHECK(bsp::finishStartupLifecycle(liveLifecycle,gen,true,true,true,true,liveBackend,livePin).live);
  CHECK(liveAdmission.arm(gen,gen,liveLifecycle.valid(gen)));
  CHECK(liveAdmission.activate(gen,gen,liveLifecycle.valid(gen)));
  auto inFlight=bsp::beginMachineIdle(liveLifecycle,liveAdmission,false);
  CHECK(inFlight.runtimeDeep&&inFlight.requiresRuntime&&liveAdmission.inFlightCount()==1);
  CHECK(bsp::idleAdmissionValid(liveLifecycle,gen,liveAdmission,true,inFlight.runtimeToken,gen));

  bsp::invalidateIdleLifecycle(liveLifecycle,liveBackend,liveAdmission,livePin,liveLate);
  CHECK(liveLate==1&&liveAdmission.current()==bsp::RuntimeDeepAdmission::Closing&&liveAdmission.inFlightCount()==1);
  CHECK(!bsp::idleAdmissionValid(liveLifecycle,gen,liveAdmission,true,inFlight.runtimeToken,gen));
  auto afterClose=bsp::beginMachineIdle(liveLifecycle,liveAdmission,false);
  CHECK(!afterClose.runtimeDeep&&!afterClose.runtimeEntry.counted);

  liveAdmission.leave(inFlight.runtimeEntry);
  CHECK(liveAdmission.current()==bsp::RuntimeDeepAdmission::Disarmed&&liveAdmission.inFlightCount()==0);
  CHECK(liveAdmission.boundLifecycle()==0&&liveAdmission.drainFailureCount()==0);
  CHECK(liveAdmission.finishClose(false)&&liveAdmission.current()==bsp::RuntimeDeepAdmission::Disarmed&&liveAdmission.drainFailureCount()==0);
 }
 std::printf("IdleTests: PASS checks=%u production lifecycle and idle-entry event-order\n",checks);
}
