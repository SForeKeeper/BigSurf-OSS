// Compile the production boot task body with a real StageMachine and bounded service doubles.
#include "../core/Harness.hpp"
#define main stage_fixture_embedded_main
#include "../stages/StageTests.cpp"
#undef main
#include "../../glue/core/UapiGate.hpp"
#include "BigSurfXeStandbyABI.h"
#include <cstring>
#include <functional>
using namespace bsxe;
using namespace bsxe_test;
using std::strcmp;
#define BSXE_UAPI 1
#define BSXE_BOOT_REPLAY_TEST 1
constexpr int kStage1WatchdogSeconds=30;
using IOReturn=int; using UInt32=unsigned; using vm_size_t=unsigned long; using thread_call_param_t=void*;
#define THREAD_NULL nullptr
constexpr int kIOReturnSuccess=0, kIOReturnBadArgument=1, kIOReturnUnsupported=-1;
static uint64_t now=1; uint64_t mach_absolute_time(){return now;}
struct IOLock {}; void IOLockLock(IOLock*){} void IOLockUnlock(IOLock*){}
struct IONotifier { void remove(){} };
struct OSString { const char *s; const char *getCStringNoCopy() const { return s; } };
struct OSSymbol : OSString {};
static int gIOGeneralInterest; static std::function<void()> onInterest;
struct IOService {
 int refs=1; IOService *provider=nullptr; BigSurfBoot::Outcome *outcome=nullptr; IONotifier notifier;
 void retain(){++refs;} void release(){--refs;} void stop(IOService*){} IOService *getProvider(){return provider;} bool isInactive(){return false;}
 template<class T> IONotifier *registerInterest(int,T,void*){if(onInterest)onInterest();return &notifier;}
 int callPlatformFunction(const OSSymbol*,bool,void*,void*,void*,void*){return kIOReturnUnsupported;}
 int callPlatformFunction(const char *name,bool,void *p1,void*,void*,void*) {
  if(!std::strcmp(name,BigSurfBoot::getOutcome)){*static_cast<BigSurfBoot::Outcome **>(p1)=outcome;return 0;}
  if(!std::strcmp(name,BigSurfBoot::failOutcome)){BigSurfBoot::decide(outcome,BigSurfBoot::State::Pending,BigSurfBoot::State::Fallback);return 0;}
  if(!std::strcmp(name,BigSurfBoot::finishOutcome)){BigSurfBoot::decide(outcome,BigSurfBoot::State::Pending,BigSurfBoot::State::Ready);return 0;}
  return -1;
 }
};
using IOPCIDevice=IOService; static IOPCIDevice *pci=nullptr; IOPCIDevice *pciFindGfx0(){if(pci)pci->retain();return pci;}
static const BigSurfBoot::Outcome *bound=nullptr; void uapiBindBootOutcome(const BigSurfBoot::Outcome *o){bound=o;} bool uapiGateSet(UapiGateMode){return true;}
struct Glue {StageMachine &machine; uint64_t seq=0;};
static std::vector<std::string> serviceLogs; void logV1(uint64_t*,int,Event,int,const char *text,void*){serviceLogs.emplace_back(text?text:"");} void serviceRefuseUnload(){} void IOLockWakeup(IOLock*,bool*,bool){}
void IOSleep(int){} int OSAddAtomic(int,volatile int *p){return *p;} void OSDecrementAtomic(volatile int *p){--*p;}
static bool cancelResult=false; static int enqueued=0; void OSIncrementAtomic(volatile int *p){++*p;} void thread_call_enter(void*){++enqueued;} bool thread_call_cancel(void*){return cancelResult;} void *current_thread(){return reinterpret_cast<void*>(1);}
// BootServiceStop.inc clears its including file's port-ready flag (BigSurfXe.cpp's gPortReady, read by bsxe_port_ready)
// before nmx_port_stop; this file is the includer here, so the flag is its own.
static int gPortReady=0, portReadyAtStop=-1;
extern "C" int bsxe_port_ready(void){return __atomic_load_n(&gPortReady,__ATOMIC_ACQUIRE);}
static int portBusy=0; int nmx_port_busy(){return portBusy;} void nmx_port_stop(){portReadyAtStop=gPortReady;}
// Doubles of the C and stage standby hooks (ServiceStandby.inc). Every non-watch hook asserts bsxe_port_ready() to
// mirror NullMoth's SX_SYSINIT locks, which panic XNU if entered before stage 1's nmx_port_start or after nmx_port_stop.
static bsxe_standby_display_fn standbyWatcher=nullptr;
static int standbyWatchCalls=0, standbyHookCalls=0, standbyEpBegins=0, standbyEpEnds=0;
static uint32_t standbyDblHeld=0, standbyDblAsleep=1, standbyDblGtHold=1, standbyDblGtReleased=0;
int bsxe_standby_display_watch(void (*fn)(uint32_t)){++standbyWatchCalls; standbyWatcher=fn; return 0;}
int bsxe_standby_snapshot(bsxe_standby_snapshot *out){
 CHECK(bsxe_port_ready()!=0); ++standbyHookCalls; std::memset(out,0,sizeof *out); out->valid=BSXE_STANDBY_RC6_POLICY; return 0;
}
int bsxe_standby_display_off(uint32_t *changed,uint32_t *held,int32_t *recovery){
 CHECK(bsxe_port_ready()!=0); ++standbyHookCalls; *changed=1; *held=standbyDblHeld=1; *recovery=0; return 0;
}
uint32_t bsxe_standby_display_asleep(void){CHECK(bsxe_port_ready()!=0); ++standbyHookCalls; return standbyDblAsleep;}
int bsxe_standby_display_on(uint32_t *changed,uint32_t *held){
 CHECK(bsxe_port_ready()!=0); ++standbyHookCalls; *changed=standbyDblHeld; *held=standbyDblHeld=0; return 0;
}
void bsxe_ep_clients_begin(void){CHECK(bsxe_port_ready()!=0); ++standbyEpBegins;}
void bsxe_ep_clients_end(void){CHECK(bsxe_port_ready()!=0); ++standbyEpEnds;}
namespace bsxe {
void stageStandbyGtState(uint32_t &hold,uint32_t &released){hold=standbyDblGtHold; released=standbyDblGtReleased;}
int32_t stageStandbyGt(bool enter){CHECK(bsxe_port_ready()!=0); standbyDblGtReleased=enter?1:0; return 0;}
}
static std::function<void()> lateHook; static unsigned observedCount=0, observedPending=0; static int observedWedged=0;
unsigned bsxe_sx_late_wait(unsigned,bsxe_sx_late*,unsigned,unsigned *count,int *wedged){*count=observedCount;*wedged=observedWedged;if(lateHook)lateHook();return observedPending;}
bool PE_parse_boot_argn(const char*,void *v,unsigned){*static_cast<int*>(v)=1;return true;}
unsigned bsxe_flr_suppressed_count(){return 0;}
class BigSurfXe : public IOService {
public:
 Harness &h; Glue glueObj; Glue *glue_; IOLock lock, *workLock_=&lock; IOService *bootCandidate_=nullptr,*bootFramebuffer_=nullptr;
 BigSurfBoot::Outcome *bootOutcome_=nullptr; IONotifier *bootInterest_=nullptr; bool bootBound_=false,bootStopping_=false,bootProviderReady_=false;
 bool sysctlsRegistered_=false,exiting_=false,workPending_=false,workerAlive_=false,monitorArmed_=false,portStarted_=false,hooksAttached_=false;
 void *timer_=nullptr,*monitor_=nullptr,*bootTask_=nullptr,*bootThread_=nullptr; volatile int timerInFlight_=0,monitorInFlight_=0,bootInFlight_=0,pmInFlight_=0;
 bool bootQueued_=false,bootPending_=false,pmStopping_=false; IONotifier *powerNotifier_=nullptr,*bootMatch_=nullptr; std::function<void()> afterLock;
 explicit BigSurfXe(Harness &v):h(v),glueObj{*v.m},glue_(&glueObj){}
 template<class F> void locked(F f){f(); if(afterLock){auto t=afterLock;afterLock={};t();}} static bool bootMatched(void*,void*,IOService*,IONotifier*); static IOReturn bootChanged(void*,void*,UInt32,IOService*,void*,vm_size_t); static void bootCall(void*,void*);
 bool standbyInFlight_=false,standbyHeld_=false;  // the runtime standby's admission flags (BigSurfXe.hpp), read by stop()
 using IOService::callPlatformFunction;
 IOReturn callPlatformFunction(const OSSymbol *name,bool,void *p1,void *p2,void *p3,void *p4);
 int32_t standbyBegin(); void standbyEnd(bool reached,bool held);
 bool userWdogPending_=false; void refreshCfg(){} void syncUapiQuiet(){} uint64_t logNowMs(){return h.now;}
 void perform(Actions &a,bool){h.perform(a);} int requestStageInternal(int n,bool); int requestUapiInternal(int n,bool){return h.uapi(n);}
 void sysctlUnregister(){} void pmLeave(){} void cancelTimer(){} void cancelMonitor(){} void hooksDetach(){} void platformFini(){++teardowns;} void release_resources(){} void envFini(){} void logFini(){} int teardowns=0;
 WorkItem current_{}; int fakeRecords=0; int32_t runStage1(const WorkItem&){return 0;} int32_t stageRun(const WorkItem&){return 0;}
 void recordNumber(const char*,int){++fakeRecords;} void completeCurrent(int32_t,EndKind,uint64_t=0); void runItem(const WorkItem&);
 void bootSchedule(); void bootRun(); bool bootStop(); void stop(IOService*);
};
static int claimsBeforeReady=0; static bool displayOwned=false;  // #108: the display glue's seams
#define BSXE_DISPLAY_CLAIM_BEFORE_READY() (++claimsBeforeReady)
#define BSXE_DISPLAY_OWNS() displayOwned
#include "../../glue/xnu/service/bsxe_display_seam.h"  // #47 I3: the seams BootStageRequest.inc calls
#include "../../glue/xnu/service/BootCoordinatorTask.inc"
#include "../../glue/xnu/service/BootCoordinator.inc"
#include "../../glue/xnu/service/BootStageRequest.inc"
#include "../../glue/xnu/service/BootCoordinatorStop.inc"
#include "../../glue/xnu/service/BootServiceStop.inc"
#include "../../glue/xnu/service/ServiceStandby.inc"
#include "../../glue/xnu/service/BootWorkCompletion.inc"
int main(){
 Harness h; h.armD2(); BigSurfXe manual(h); CHECK_EQ(manual.requestStageInternal(1,false),0); h.drainPass(); CHECK_EQ(h.m->highest(),1);
 IOService gfx,fb; pci=&gfx; BigSurfBoot::Outcome o{BigSurfBoot::version,sizeof o,100,uint32_t(BigSurfBoot::State::Pending)};
 fb.provider=&gfx; fb.outcome=&o; fb.retain(); BigSurfXe xe(h); xe.bootCandidate_=&fb; xe.bootRun();
 CHECK(!xe.bootBound_); CHECK(h.m->state()==State::ArmedIdle); CHECK(BigSurfBoot::load(&o)==BigSurfBoot::State::Fallback);
 fb.release();
 // Another first-publish match arrives during subscription, before the first binding commits.
 for(int same=0;same<2;++same) {
  Harness hm; hm.armD2(); BigSurfXe x(hm); IOService first,second;
  BigSurfBoot::Outcome om{BigSurfBoot::version,sizeof om,100,uint32_t(BigSurfBoot::State::Pending)};
  first.provider=&gfx;first.outcome=&om;second.provider=&gfx;second.outcome=&om;
  first.retain();x.bootCandidate_=&first;IOService *extra=same?&first:&second;
  onInterest=[&]{CHECK(BigSurfXe::bootMatched(&x,nullptr,extra,nullptr));};
  x.bootRun();onInterest={};CHECK(x.bootBound_);CHECK(x.bootCandidate_==extra);
  CHECK_EQ(first.refs,same?3:2);CHECK_EQ(second.refs,same?1:2);
  x.bootRun();CHECK(x.bootCandidate_==nullptr);CHECK_EQ(first.refs,2);CHECK_EQ(second.refs,1);
  CHECK(BigSurfBoot::load(&om)==BigSurfBoot::State::Pending);first.release();
 }
 // Real StageRunner timeout/late wedge flows through the real machine completion into bootRun.
 Harness h2; h2.armD2(); CHECK_EQ(h2.request(4),0); h2.drainPass(); CHECK_EQ(h2.request(5),0); auto work=h2.next();
 Fixture f; f.scriptProbe(); CHECK_EQ(f.run(item(Work::ProbeStart,2)),0);
 f.xe.storeCalls["rcs0-wc"]={StoreScript{true},StoreScript{}}; f.xe.lateScript[0]=bsxe_sx_late{1,5004,-125}; f.xe.lateWedged=1;
 int rc=f.run(work); CHECK_EQ(rc,kRcFenceTimeout); CHECK_EQ(f.sink.get(5,"wedged"),std::string("1"));
 CHECK(h2.end(work,rc,EndKind::Returned)==Claim::Won); CHECK(h2.m->state()==State::Failed);
 IOService fb2; BigSurfBoot::Outcome o2{BigSurfBoot::version,sizeof o2,100,uint32_t(BigSurfBoot::State::Pending)}; fb2.outcome=&o2;
 BigSurfXe xe2(h2); xe2.bootBound_=true; xe2.bootFramebuffer_=&fb2; xe2.bootOutcome_=&o2; xe2.bootRun();
 CHECK(BigSurfBoot::load(&o2)==BigSurfBoot::State::Fallback); CHECK(h2.uapi(true)!=0);
 // A stage request after stop admission must be refused by the quiescing machine.
 Harness h3; h3.armD2(); BigSurfXe xe3(h3); xe3.afterLock=[&]{CHECK(xe3.requestStageInternal(1,false)!=0);};
 xe3.stop(nullptr); CHECK(h3.m->state()==State::ArmedIdle); CHECK_EQ(xe3.teardowns,1);
 // The runtime standby holds a head dark, or its display call is in flight: stop keeps the service, because after
 // an unload nothing could relight that head. Nothing is torn down and the machine is not set quiescing.
 for(int held=0;held<2;++held) {
  Harness hs; hs.armD2(); BigSurfXe xs(hs); (held?xs.standbyHeld_:xs.standbyInFlight_)=true; serviceLogs.clear();
  xs.stop(nullptr); CHECK_EQ(xs.teardowns,0); CHECK(!hs.m->quiescing());
  CHECK(serviceLogs==std::vector<std::string>({"what=stop device-held=1"}));
 }
 // Refused stop while work is live must deny the bound outcome.
 Harness h4; h4.armD2(); CHECK_EQ(h4.request(1),0); BigSurfXe xe4(h4);
 BigSurfBoot::Outcome o4{BigSurfBoot::version,sizeof o4,100,uint32_t(BigSurfBoot::State::Pending)}; xe4.bootOutcome_=&o4; xe4.bootBound_=true;
 xe4.stop(nullptr); CHECK(BigSurfBoot::load(&o4)==BigSurfBoot::State::Stopped);
 // Watchdog wins during replay observation: no simulated terminal record is published.
 Harness h5; h5.armD2(); CHECK_EQ(h5.request(4),0); h5.drainPass(); CHECK_EQ(h5.request(5),0); auto w5=h5.next();
 BigSurfXe xe5(h5); xe5.bootBound_=true; xe5.current_=w5; lateHook=[&]{CHECK(h5.fire(w5.epoch)==Claim::Won);};
 serviceLogs.clear(); xe5.runItem(w5); lateHook={}; CHECK(h5.m->state()==State::Quarantined); CHECK_EQ(xe5.fakeRecords,0); CHECK(serviceLogs==std::vector<std::string>({"what=boot-replay-refused reason=watchdog-won"}));
 CHECK_EQ(h5.m->record(5).valueCount,0u);
 // Queued matching/interest callbacks coalesce and retain until the real task drains.
 Harness h6; h6.armD2(); BigSurfXe xe6(h6); IOService fb6; BigSurfBoot::Outcome o6{BigSurfBoot::version,sizeof o6,100,uint32_t(BigSurfBoot::State::Pending)};
 fb6.provider=&gfx; fb6.outcome=&o6; xe6.bootTask_=reinterpret_cast<void*>(2); enqueued=0;
 CHECK(BigSurfXe::bootMatched(&xe6,nullptr,&fb6,nullptr)); CHECK_EQ(fb6.refs,2); CHECK_EQ(xe6.refs,2); CHECK_EQ(enqueued,1);
 BigSurfXe::bootChanged(&xe6,nullptr,0,&fb6,nullptr,0); CHECK_EQ(enqueued,1); BigSurfXe::bootCall(&xe6,nullptr);
 CHECK_EQ(xe6.refs,1); CHECK(xe6.bootBound_); CHECK(h6.m->state()==State::Running);
 // Cancel queued work before stop: task retain is returned and no callback is executed.
 Harness h7; h7.armD2(); BigSurfXe xe7(h7); xe7.bootTask_=reinterpret_cast<void*>(2); xe7.bootSchedule(); CHECK_EQ(xe7.refs,2);
 cancelResult=true; CHECK(xe7.bootStop()); cancelResult=false; CHECK_EQ(xe7.refs,1); CHECK_EQ(xe7.bootInFlight_,0);
 // Winning replay records actual zero observations and preserves the real S5 result separately.
 {
  Harness h9; h9.armD2(); CHECK_EQ(h9.request(4),0); h9.drainPass(); CHECK_EQ(h9.request(5),0); auto w=h9.next();
  BigSurfXe x(h9); x.bootBound_=true; x.current_=w; serviceLogs.clear(); x.runItem(w);
  const auto &r=h9.m->record(5); CHECK_EQ(r.result,kRcFenceTimeout); CHECK_EQ(r.valueCount,5u);
  const char *keys[]={"test-real-s5-rc","test-observed-parked","test-observed-pending","test-observed-wedged","test-simulated-late-wedged"};
  for(unsigned i=0;i<5;++i){CHECK(!std::strcmp(r.values[i].key,keys[i]));CHECK_EQ(r.values[i].number,i==4?1:0);} CHECK(serviceLogs.empty());
 }
 // Nonzero observations refuse injection and retain the real success result.
 for(int variant=0;variant<3;++variant) {
  Harness hr; hr.armD2(); CHECK_EQ(hr.request(4),0); hr.drainPass(); CHECK_EQ(hr.request(5),0); auto w=hr.next();
  BigSurfXe x(hr); x.bootBound_=true; x.current_=w; observedCount=variant==0; observedPending=variant==1; observedWedged=variant==2;
  serviceLogs.clear(); x.runItem(w); CHECK_EQ(hr.m->record(5).result,kRcPass); CHECK_EQ(hr.m->record(5).valueCount,0u);
  const char *expected=variant==0?"what=boot-replay-refused reason=observed parked=1 pending=0 wedged=0":
                       variant==1?"what=boot-replay-refused reason=observed parked=0 pending=1 wedged=0":
                                  "what=boot-replay-refused reason=observed parked=0 pending=0 wedged=1";
  CHECK(serviceLogs==std::vector<std::string>({expected}));
  observedCount=observedPending=0; observedWedged=0;
 }
 // No automatic binding means the replay is ineligible, leaving real S5 untouched.
 {
  Harness hi; hi.armD2(); CHECK_EQ(hi.request(4),0); hi.drainPass(); CHECK_EQ(hi.request(5),0); auto w=hi.next();
  BigSurfXe x(hi); x.current_=w; serviceLogs.clear(); x.runItem(w); CHECK_EQ(hi.m->record(5).result,kRcPass);
  CHECK(serviceLogs==std::vector<std::string>({"what=boot-replay-refused reason=ineligible"}));
 }
 // Actual coordinator consumes real Open state and provider result; failed preparation closes U.
 for (int variant=0;variant<3;++variant) {
  Harness hx; hx.armD2(); CHECK_EQ(hx.request(5),0); hx.drainPass(); CHECK_EQ(hx.uapi(true),0);
  auto u=hx.next(); CHECK(u.work==Work::UapiOpen); CHECK(hx.end(u,0,EndKind::Returned)==Claim::Won); CHECK(hx.m->state()==State::Open);
  IOService fbx; BigSurfBoot::Outcome ox{BigSurfBoot::version,sizeof ox,100,uint32_t(BigSurfBoot::State::Pending)}; fbx.outcome=&ox;
  BigSurfXe x(hx); x.bootBound_=true; x.bootFramebuffer_=&fbx; x.bootOutcome_=&ox; x.bootProviderReady_=(variant!=0);
  if(variant==2) __atomic_store_n(&ox.state,uint32_t(BigSurfBoot::State::Fallback),__ATOMIC_SEQ_CST);
  x.bootRun();
  if(variant==1) { CHECK(BigSurfBoot::load(&ox)==BigSurfBoot::State::Ready); CHECK(hx.m->state()==State::Open); }
  else { CHECK(BigSurfBoot::load(&ox)==BigSurfBoot::State::Fallback); CHECK(hx.m->state()==State::Running); CHECK(hx.next().work==Work::UapiClose); }
 }
 // #108: Open with providers: the display glue's claim runs, then Ready; without providers no claim, the hold fails
 // and U closes, unless xe display owns the panel (its U close is refused, so it is not asked for); after a timeout
 // the 1 Hz reruns do not ask either.
 for (int variant=0;variant<3;++variant) {
  Harness hx; hx.armD2(); CHECK_EQ(hx.request(5),0); hx.drainPass(); CHECK_EQ(hx.uapi(true),0);
  auto u=hx.next(); CHECK(u.work==Work::UapiOpen); CHECK(hx.end(u,0,EndKind::Returned)==Claim::Won); CHECK(hx.m->state()==State::Open);
  IOService fbx; BigSurfBoot::Outcome ox{BigSurfBoot::version,sizeof ox,100,uint32_t(BigSurfBoot::State::Pending)}; fbx.outcome=&ox;
  BigSurfXe x(hx); x.bootBound_=true; x.bootFramebuffer_=&fbx; x.bootOutcome_=&ox; x.bootProviderReady_=(variant==0);
  claimsBeforeReady=0; displayOwned=(variant==2);
  if(variant==2) __atomic_store_n(&ox.state,uint32_t(BigSurfBoot::State::Fallback),__ATOMIC_SEQ_CST);
  x.bootRun();
  if(variant==0) { CHECK_EQ(claimsBeforeReady,1); CHECK(BigSurfBoot::load(&ox)==BigSurfBoot::State::Ready); CHECK(hx.m->state()==State::Open); }
  if(variant==1) { CHECK_EQ(claimsBeforeReady,0); CHECK(BigSurfBoot::load(&ox)==BigSurfBoot::State::Fallback); CHECK(hx.next().work==Work::UapiClose); }
  if(variant==2) { x.bootRun(); CHECK_EQ(claimsBeforeReady,0); CHECK(hx.m->state()==State::Open); }
  displayOwned=false;
 }
 // Stop refusal after coordinator drain must retain binding and framebuffer lifetime.
 Harness h8; h8.armD2(); BigSurfXe xe8(h8); IOService fb8; BigSurfBoot::Outcome o8{BigSurfBoot::version,sizeof o8,100,uint32_t(BigSurfBoot::State::Pending)};
 fb8.outcome=&o8; fb8.retain(); xe8.bootFramebuffer_=&fb8; xe8.bootOutcome_=&o8; xe8.bootBound_=true; xe8.portStarted_=true; bound=&o8; portBusy=1; gPortReady=1;
 xe8.stop(nullptr); portBusy=0; CHECK(BigSurfBoot::load(&o8)==BigSurfBoot::State::Stopped); CHECK(bound==&o8); CHECK_EQ(fb8.refs,2); CHECK_EQ(xe8.teardowns,0);
 CHECK_EQ(gPortReady,1); CHECK_EQ(portReadyAtStop,-1); CHECK(xe8.portStarted_);  // #948: a refused stop leaves the port running and readable
 bound=nullptr; fb8.release();
 // #948: a stop that goes through clears the port-ready flag before nmx_port_stop, so no readout takes a shim lock the stop frees.
 Harness h9; BigSurfXe xe9(h9); xe9.portStarted_=true;
 xe9.stop(nullptr); CHECK_EQ(portReadyAtStop,0); CHECK_EQ(gPortReady,0); CHECK(!xe9.portStarted_); CHECK_EQ(xe9.teardowns,1);
 // #1041: BigSurfXe::start registers the service at stage 0 before stage 1's nmx_port_start runs NullMoth's SX_SYSINITs.
 // BSXE_STANDBY_WATCH stores the watcher without taking a shim lock; CAPTURE, DISPLAY_OFF, DISPLAY_SLEPT and DISPLAY_ON
 // are refused with -ENODEV and zero held/released debt until both gPortReady is set and a stage >= 2 holds the device.
 {
  Harness hs; hs.armD2(); BigSurfXe xs(hs);
  OSSymbol fn{{BSXE_STANDBY_FUNCTION}};
  auto req=[](uint32_t action){
   bsxe_standby_request r{}; r.version=BSXE_STANDBY_ABI_VERSION; r.size=sizeof r; r.action=action; return r;
  };
  auto watchFn=[](uint32_t){};
  gPortReady=0; standbyWatchCalls=standbyHookCalls=standbyEpBegins=standbyEpEnds=0; standbyWatcher=nullptr;
  standbyDblHeld=standbyDblGtReleased=0;
  // Stage 0 (armed-idle, before stage 1): WATCH succeeds lock-free; the other four actions refuse with -ENODEV.
  auto rw=req(BSXE_STANDBY_WATCH); rw.watch=watchFn;
  CHECK_EQ(xs.callPlatformFunction(&fn,true,&rw,nullptr,nullptr,nullptr),kIOReturnSuccess);
  CHECK_EQ(rw.rc,0); CHECK_EQ(standbyWatchCalls,1); CHECK(standbyWatcher==watchFn); CHECK_EQ(standbyHookCalls,0);
  const uint32_t actions[]={BSXE_STANDBY_CAPTURE,BSXE_STANDBY_DISPLAY_OFF,BSXE_STANDBY_DISPLAY_SLEPT,BSXE_STANDBY_DISPLAY_ON};
  for(uint32_t action:actions) {
   auto r=req(action);
   CHECK_EQ(xs.callPlatformFunction(&fn,true,&r,nullptr,nullptr,nullptr),kIOReturnSuccess);
   CHECK_EQ(r.rc,-kENODEV);
   CHECK_EQ(action==BSXE_STANDBY_CAPTURE?r.before_rc:r.transition_rc,-kENODEV);
   CHECK_EQ(action==BSXE_STANDBY_CAPTURE?r.transition_rc:r.before_rc,0);
   CHECK_EQ(r.transitioned,0u); CHECK_EQ(r.heads_held,0u); CHECK_EQ(r.heads_asleep,0u); CHECK_EQ(r.gt_released,0u);
  }
  CHECK_EQ(standbyHookCalls,0); CHECK_EQ(standbyEpBegins,0); CHECK(!xs.standbyHeld_); CHECK(!xs.standbyInFlight_);
  // Stage 1 complete (port ready, SYSINITs ran) without stage 2: still no device held, still refused with -ENODEV.
  CHECK_EQ(hs.request(1),0); hs.drainPass(); gPortReady=1;
  CHECK(!hs.m->deviceHeld());
  for(uint32_t action:actions) {
   auto r=req(action);
   CHECK_EQ(xs.callPlatformFunction(&fn,true,&r,nullptr,nullptr,nullptr),kIOReturnSuccess);
   CHECK_EQ(r.rc,-kENODEV); CHECK_EQ(r.heads_held,0u); CHECK_EQ(r.gt_released,0u);
  }
  CHECK_EQ(standbyHookCalls,0); CHECK_EQ(standbyEpBegins,0);
  // Stages 2..5 + U open (device held, port ready): standby calls are admitted and run through to the bridge/GT seams.
  CHECK_EQ(hs.request(5),0); hs.drainPass(); CHECK_EQ(hs.uapi(true),0);
  auto u=hs.next(); CHECK(hs.end(u,0,EndKind::Returned)==Claim::Won); CHECK(hs.m->state()==State::Open); CHECK(hs.m->deviceHeld());
  auto rs=req(BSXE_STANDBY_DISPLAY_SLEPT);
  CHECK_EQ(xs.callPlatformFunction(&fn,true,&rs,nullptr,nullptr,nullptr),kIOReturnSuccess);
  CHECK_EQ(rs.rc,0); CHECK_EQ(rs.heads_asleep,1u); CHECK_EQ(rs.gt_released,1u); CHECK_EQ(standbyEpBegins,1);
  auto ro=req(BSXE_STANDBY_DISPLAY_ON);
  CHECK_EQ(xs.callPlatformFunction(&fn,true,&ro,nullptr,nullptr,nullptr),kIOReturnSuccess);
  CHECK_EQ(ro.rc,0); CHECK_EQ(ro.transitioned,1u); CHECK_EQ(ro.gt_released,0u); CHECK_EQ(standbyEpEnds,1);
  // Restart releases the still-attached device. A later capture must stop before GT/AUX access.
  Actions released;
  CHECK(hs.m->release(ReleaseReason::Restart,hs.now,released)); CHECK(hs.m->deviceHeld());
  const int callsBeforeRelease=standbyHookCalls;
  auto capture=req(BSXE_STANDBY_CAPTURE);
  CHECK_EQ(xs.callPlatformFunction(&fn,true,&capture,nullptr,nullptr,nullptr),kIOReturnSuccess);
  CHECK_EQ(capture.rc,-kENODEV); CHECK_EQ(standbyHookCalls,callsBeforeRelease);
  gPortReady=0;
 }
 return finishSuite("boot-coordinator-actual-body");
}
