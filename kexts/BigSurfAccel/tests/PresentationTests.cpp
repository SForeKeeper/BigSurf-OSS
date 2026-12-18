// Actual callback and copy operation compiled against host IOKit doubles.
#define BIGSURF_ACCEL_KEXT 1
#include "../src/Presentation.cpp"
#include "../../BigSurfXe/tests/core/Check.hpp"
#include <cstring>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <vector>
#include <string>
#include <array>
#include <algorithm>

// The family stores its notification fields inside the transaction object.
struct TestTransaction : IOAccelDisplayPipeTransaction2 {
 alignas(8) uint8_t family[0x200]{};
};
static std::vector<std::string> events;
void recordEvent(const char *event) { events.emplace_back(event); }

OSObject *kOSBooleanTrue=nullptr;
IOAccelDisplayPipeTransaction2 *IOAccelLegacyDisplayPipe::duringFree=nullptr;
static IOSurface *plane=nullptr; static OSObject *resource=nullptr;
static IOMemoryDescriptor *desc=nullptr; static uint64_t width=2,height=2,pitch=12; static unsigned format=bsaccel::kBGRA;
static unsigned planeReads=0, resourceReads=0, dirtyReads=0, idReads=0, surfaceID=7;
IOSurface *IOAccelDisplayPipeTransaction2::getPlaneIOSurface(unsigned a,unsigned b) const { ++planeReads; CHECK_EQ(a,0u); CHECK_EQ(b,0u); return plane; }
OSObject *IOAccelDisplayPipeTransaction2::getPlaneResource(unsigned a,unsigned b) const { ++resourceReads; CHECK_EQ(a,0u); CHECK_EQ(b,0u); return resource; }
static uint64_t txDirty=0; static unsigned txOptions=0; static const void *txPostCsc=nullptr;
uint64_t IOAccelDisplayPipeTransaction2::getTransactionDirtyBits() const {++dirtyReads;return txDirty;}
static uint64_t txTimeStamp=0; static unsigned timeStampReads=0;   // #841
uint64_t IOAccelDisplayPipeTransaction2::getTimeStamp() const {++timeStampReads;return txTimeStamp;}
unsigned IOAccelDisplayPipeTransaction2::getTransactionOptions() const {return txOptions;}
const void *IOAccelDisplayPipeTransaction2::getPipePreCSCLinearizationVID() const {return nullptr;}
const void *IOAccelDisplayPipeTransaction2::getPipePostCSCGammaVID() const {return txPostCsc;}
static IOAccelDisplayPipeTransaction2::ColorMatrix txMatrix{};
IOAccelDisplayPipeTransaction2::ColorMatrix IOAccelDisplayPipeTransaction2::getPipeColorMatrix() const {return txMatrix;}
// #604: the post-gamma table of the transaction: count entries of R, G, B floats (the family's layout).
static std::vector<std::array<float,3>> txGamma; static bool txGammaTable=false; static int gammaReads=0;
IOAccelDisplayPipeGammaTable2 *IOAccelDisplayPipeTransaction2::getPipePostGammaTable() const {
 return txGammaTable?reinterpret_cast<IOAccelDisplayPipeGammaTable2 *>(&txGamma):nullptr;}
unsigned IOAccelDisplayPipeGammaTable2::getTableCount() const {return unsigned(txGamma.size());}
void IOAccelDisplayPipeGammaTable2::getTableEntry(unsigned i,float *r,float *g,float *b) const {
 CHECK(i<txGamma.size()); ++gammaReads; *r=txGamma[i][0]; *g=txGamma[i][1]; *b=txGamma[i][2];}
IOMemoryDescriptor *IOSurface::getMemoryDescriptor() const {return desc;}
unsigned long long IOSurface::getWidth() const {return width;}
unsigned long long IOSurface::getHeight() const {return height;}
unsigned long long IOSurface::getBytesPerRow() const {return pitch;}
unsigned IOSurface::getPixelFormat() const {return format;}
unsigned IOSurface::getSurfaceID() const {++idReads;return surfaceID;}
struct Framebuffer: IOService {
 std::mutex lock, barrier; std::condition_variable cv; bool block=false, entered=false, resume=false; bool ready=true; uint8_t data[32]; uint64_t w=2,h=2,p=10; int calls=0;
 std::map<std::string,unsigned long long> props;  // #676 readouts: PresentPinsHeld, PresentPinsReleased, PresentPinsLeakedUnconfirmed
 std::map<std::string,std::string> propsStr;       // #676 R19: the first-occurrence record
 bool setProperty(const char *k,unsigned long long v,unsigned) override {props[k]=v; return true;}
 IOReturn callPlatformFunction(const char *name,bool,void *arg,void *,void *,void *) override {
  if(std::strcmp(name,bsaccel::kBindGpuSelector)==0){recordEvent(arg?"bind":"unbind");bound=static_cast<IOService *>(arg);return kIOReturnSuccess;}
  if(std::strcmp(name,bsaccel::kFlipSelector)==0){
   auto &r=*static_cast<bsaccel::FlipRequest *>(arg); CHECK(r.version==2u||r.version==3u); CHECK(r.done); CHECK_EQ(r.pitch,pitch);
   versions.push_back(r.version); if(r.version>maxFlipVersion) return kIOReturnBadArgument;   // #841: a framebuffer before 3
   ++flips; recordEvent(r.pin?"flip":"flip-ram"); if(flipRc) return flipRc; if(r.pin&&pinFlipRc) return pinFlipRc;
   if(r.version==3u){ asked=r.present; r.present.vrr=answer.vrr; r.present.outcome=answer.outcome;   // the head's answer
    r.present.minFrame=answer.minFrame; r.present.maxFrame=answer.maxFrame; r.present.target=answer.target; }
   supersede(); last=r; takeLease(r); if(latchInCall) latch(); return kIOReturnSuccess;
  }
  if(std::strcmp(name,bsaccel::kGammaSelector)==0){++gammaCalls;gamma=*static_cast<bsaccel::GammaRequest *>(arg);return gammaRc;}
  std::lock_guard<std::mutex> g(lock); recordEvent("endpoint"); ++calls; CHECK(std::strcmp(name,bsaccel::kCopySelector)==0);
  if(!ready) return kIOReturnNotAttached;
  { std::unique_lock<std::mutex> b(barrier); if(block) {entered=true;cv.notify_all();cv.wait(b,[&]{return resume;});} }
  const auto &request=*static_cast<bsaccel::CopyRequest *>(arg);
  if (request.version!=bsaccel::kCopyVersion || !request.source) return kIOReturnBadArgument;
  if (request.format!=bsaccel::kBGRA) return kIOReturnUnsupported;
  bsaccel::CopyDestination d{data,sizeof data,static_cast<uint32_t>(w),static_cast<uint32_t>(h),p};
  return bsaccel::copyScanout(request,d)?0:kIOReturnBadArgument;
 }
 void mode(uint64_t nw,bool success){std::lock_guard<std::mutex> g(lock);if(success)w=nw;}
 int gammaCalls=0; IOReturn gammaRc=0; bsaccel::GammaRequest gamma{};   // #604 kGammaSelector
 std::string requests; int publishes=0;   // #128 "BigSurfAccelRequests"
 bool setProperty(const char *key,const char *value) override {
  propsStr[key]=value;                       // #676 R19: PresentPinsLeakedFirst rides here too
  if(std::strcmp(key,"BigSurfAccelRequests")==0){requests=value; ++publishes;}
  return true;}
 void stop(){std::lock_guard<std::mutex> g(lock);ready=false;}
 // Flip endpoint: one pending request; a new one (or the framebuffer's own RAM flip, supersede()) ends it
 // with its done first, as BigSurfFlipScanout does.
 IOService *bound=nullptr; IOReturn flipRc=0, pinFlipRc=0; bool latchInCall=false; int flips=0; bsaccel::FlipRequest last{};
 // #841: the flip versions asked, the newest the framebuffer takes, the last present request and the answer
 std::vector<uint32_t> versions; uint32_t maxFlipVersion=3; bsaccel::FlipPresent asked{}, answer{};
 void latch(uint64_t tick=1234){CHECK(last.done); auto r=last; last.done=nullptr; recordEvent("latch"); r.done(r.ctx,tick);
              runLeases(true);}
 void supersede(){if(!last.done) return; auto r=last; last.done=nullptr; recordEvent("superseded"); r.done(r.ctx,99);}
 // #676: leases ride the flip like the framebuffer's own two slots: a superseded lease is carried, a request adds
 // its own, a third is reported unlatched at once (the production overflow rule), and a latch reports them all.
 struct L{void(*fn)(void*,bool)=nullptr;void*ctx=nullptr;} lease[2];
 void takeLease(const bsaccel::FlipRequest &r){
  if(!r.pins) return;
  for(auto &l:lease) if(!l.fn){l.fn=r.pins; l.ctx=r.pinsCtx; recordEvent("lease"); return;}
  recordEvent("lease-overflow"); r.pins(r.pinsCtx,false);}
 void runLeases(bool latched){L l[2]; for(int i=0;i<2;i++){l[i]=lease[i]; lease[i]={};}
  for(auto &x:l) if(x.fn){recordEvent(latched?"lease-latched":"lease-dropped"); x.fn(x.ctx,latched);}}
};
// BigSurfXe nub double: one Arm per surface transaction, one End per armed wait, fn fired on demand.
struct Nub: IOService {
 uint32_t state=0; IOReturn rc=0; bool fireInArm=false; int arms=0, ends=0, token=0; void (*fn)(void *)=nullptr; void *ctx=nullptr, *armed=nullptr;
 IOReturn callPlatformFunction(const char *name,bool,void *arg,void *,void *,void *) override {
  if(std::strcmp(name,bsaccel::kSurfaceWaitArmSelector)==0){
   auto &w=*static_cast<bsaccel::BsxeSurfaceWait *>(arg); CHECK_EQ(w.version,2u); CHECK_EQ(w.surface,7u); CHECK(w.identity); CHECK(w.fn && w.ctx); CHECK(!armed);
   ++arms; recordEvent("arm"); if(rc) return rc; w.state=state;
   if(state==2){fn=w.fn;ctx=w.ctx;armed=w.wait=&token; if(fireInArm) fire();}
   return kIOReturnSuccess;
  }
  if(std::strcmp(name,kBsxeScanoutPinSelector)==0){
   auto &p=*static_cast<BsxeScanoutPin *>(arg); CHECK_EQ(p.version,1u); CHECK(p.memory); CHECK_EQ(p.pitch,pitch); CHECK(pins<64);
   ++pins; recordEvent("pin"); if(pinRc) return pinRc; p.pin=&tokens[pins]; p.gpuAddress=0x40000ull*pins; live.push_back(p.pin); return kIOReturnSuccess;
  }
  if(std::strcmp(name,kBsxeScanoutUnpinSelector)==0){
   auto at=std::find(live.begin(),live.end(),arg); CHECK(at!=live.end()); if(at!=live.end()) live.erase(at); ++unpins; recordEvent("unpin"); return kIOReturnSuccess;
  }
  if(std::strcmp(name,kBsxeTransactionSelector)==0){   // #989: before the fence wait is armed
   auto &t=*static_cast<BsxeKmsTransaction *>(arg); CHECK_EQ(t.version,1u); CHECK_EQ(t.slot,slot); CHECK(!armed);
   ++announces; recordEvent("announce"); return announceRc;
  }
   if(std::strcmp(name,kBsxeGtFreqSelector)==0){
   auto &f=*static_cast<BsxeGtFreq *>(arg); CHECK_EQ(f.version,1u); CHECK(f.limits); recordEvent("gt-limits");
   ++gtLimits; f.min=f.max=800; f.rpe=1000; f.rp0=1950; f.act=1200; return kIOReturnSuccess;
  }
 CHECK(std::strcmp(name,bsaccel::kSurfaceWaitEndSelector)==0); CHECK(armed && arg==armed); armed=nullptr; fn=nullptr; ++ends; recordEvent("end"); return kIOReturnSuccess;
 }
 void fire(){CHECK(fn); auto f=fn; fn=nullptr; f(ctx);}
 // Scanout mappings: every pin is unpinned exactly once (live holds the outstanding ones).
 IOReturn pinRc=0; int pins=0, unpins=0; int tokens[65]={}; std::vector<void *> live;
 int gtLimits=0;
 unsigned slot=0; IOReturn announceRc=0; int announces=0;
};
// D4b Stage 3: fenced surfaces flip to their own pages and complete at the latch; the rest are copied.
static void flipCases(){
 testFlipArg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx,tx2;
 IOSurface s[6]; IOMemoryDescriptor d[6]; IOMemoryMap m[6]; uint8_t source[24]={};
 for(int i=0;i<6;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 auto pinnedLive=[&](int token){return std::find(nub.live.begin(),nub.live.end(),&nub.tokens[token])!=nub.live.end();};
 CHECK(pipe->bindFramebuffer(&fb,&nub,false)); CHECK(fb.bound==&nub);
 // Fence then flip: no copy and no CPU mapping; the transaction completes only after done.
 use(0); nub.state=2;
 {int sig=pipe->signals,c=fb.calls; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.pins,1); CHECK_EQ(fb.flips,0);
  CHECK(!pipe->isTransactionComplete(&tx)); nub.fire(); CHECK_EQ(pipe->signals,sig+1);
  CHECK(!pipe->isTransactionComplete(&tx)); CHECK_EQ(fb.flips,1); CHECK(fb.last.pin==&nub.tokens[1]); CHECK_EQ(fb.last.gpuAddress,0x40000ull); CHECK_EQ(nub.ends,1);
  CHECK(!pipe->isTransactionComplete(&tx)); fb.latch(); CHECK_EQ(pipe->signals,sig+2); CHECK(pipe->isTransactionComplete(&tx));
  CHECK(!pipe->isTransactionComplete(&tx)); CHECK_EQ(fb.calls,c); CHECK_EQ(m[0].refs,1);}
 // A signaled fence flips inside perform; done fired inside the flip call completes at the first ask.
 nub.state=1;
 {int f=fb.flips; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.flips,f+1); CHECK(fb.last.pin);
  CHECK(!pipe->isTransactionComplete(&tx)); fb.latch(); CHECK(pipe->isTransactionComplete(&tx)); CHECK_EQ(nub.pins,1);}
 fb.latchInCall=true;
 {int sig=pipe->signals; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(pipe->signals,sig+1); CHECK(pipe->isTransactionComplete(&tx));}
 fb.latchInCall=false;
 // No fence: copy, then back to the RAM binding while a surface is shown; at once when RAM is shown.
 use(1); nub.state=0;
 {int c=fb.calls,f=fb.flips; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.pins,2); CHECK_EQ(fb.calls,c+1); CHECK_EQ(fb.flips,f+1); CHECK(!fb.last.pin);
  CHECK(!pipe->isTransactionComplete(&tx)); fb.latch(); CHECK(pipe->isTransactionComplete(&tx)); CHECK_EQ(m[1].refs,2);
  int sig=pipe->signals; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.calls,c+2); CHECK_EQ(fb.flips,f+1); CHECK_EQ(pipe->signals,sig+1);
  CHECK(pipe->isTransactionComplete(&tx)); CHECK_EQ(m[1].refs,2);}
 // A refused pin and a refused flip fall back to the copy.
 use(2); nub.state=1; nub.pinRc=kIOReturnNoMemory;
 {int c=fb.calls,f=fb.flips,sig=pipe->signals; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.pins,3); CHECK(nub.live.size()==2);
  CHECK_EQ(fb.flips,f); CHECK_EQ(fb.calls,c+1); CHECK_EQ(pipe->signals,sig+1); CHECK(pipe->isTransactionComplete(&tx));}
 nub.pinRc=0; use(0); fb.flipRc=kIOReturnUnsupported;
 {int c=fb.calls,f=fb.flips; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.flips,f+1); CHECK_EQ(fb.calls,c+1); CHECK(pipe->isTransactionComplete(&tx));}
 fb.flipRc=0;
 // A second perform while a flip is pending supersedes it: the first done runs inside the new request, and
 // neither it nor a late repeat of it completes the new transaction, which completes at its own latch.
 {use(0); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(fb.last.pin==&nub.tokens[1]); auto first=fb.last; use(1); int c=fb.calls;
  CHECK_EQ(pipe->performTransaction(&tx2),0); CHECK(fb.last.pin==&nub.tokens[2]); CHECK_EQ(fb.calls,c); CHECK(first.ctx!=fb.last.ctx);
  CHECK(!pipe->isTransactionComplete(&tx)); CHECK(!pipe->isTransactionComplete(&tx2));
  first.done(first.ctx,77); CHECK(!pipe->isTransactionComplete(&tx2));
  fb.latch(); CHECK(pipe->isTransactionComplete(&tx2));}
 // A flip the framebuffer supersedes (its RAM flip before a mode switch) completes its transaction.
 {use(1); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(fb.last.pin==&nub.tokens[2]); CHECK(!pipe->isTransactionComplete(&tx));
  int sig=pipe->signals; fb.supersede(); CHECK_EQ(pipe->signals,sig+1); CHECK(pipe->isTransactionComplete(&tx));}
 // Eviction never unpins the shown entry, even when it is the least recently used.
 fb.flipRc=kIOReturnUnsupported;
 for(int i:{3,4,5,2,0}){use(i); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));}
 CHECK(pinnedLive(2)); CHECK_EQ(d[1].completes,0); CHECK_EQ(d[3].completes,1); CHECK_EQ(d[4].completes,1);
 // #676: every flip above was refused, so nothing latched and the evicted surface's pin is held, not freed.
 CHECK(pinnedLive(1));
 // A flip that latches releases the held pins (the framebuffer reports the lease at its latch).
 {fb.flipRc=0; use(3); CHECK_EQ(pipe->performTransaction(&tx),0); fb.latch(); CHECK(!pinnedLive(1));}
 fb.flipRc=0;
 // free with a surface shown: RAM flip, its done, unpin, unbind, then the base free.
 events.clear(); fb.latchInCall=true; pipe->free(); fb.latchInCall=false;
 auto at=[&](const char *e){return std::find(events.begin(),events.end(),std::string(e))-events.begin();};
 CHECK(at("flip-ram")<at("latch")); CHECK(at("latch")<at("unbind")); CHECK(at("unbind")<at("base-free"));
 // #676: the pin is released by the lease the flip carries, reported from the latch callback.
 CHECK(at("lease-latched")>=at("latch")); CHECK(at("unpin")>at("lease-latched"));
 CHECK(at("base-free")<static_cast<long>(events.size())); CHECK(nub.live.empty()); CHECK_EQ(nub.unpins,nub.pins-1);
 // free with the family's RAM flip still armed and the plane's never latching: the bounded wait ends and a
 // request with an inert done replaces it.
 testFlipArg=1; pipe=new BigSurfDisplayPipe; CHECK(pipe->bindFramebuffer(&fb,&nub,false)); testFlipArg=0;
 use(0); {CHECK_EQ(pipe->performTransaction(&tx),0); fb.latch(); CHECK(pipe->isTransactionComplete(&tx));}
 use(1); nub.state=0; {int f=fb.flips; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.flips,f+1); CHECK(!fb.last.pin); CHECK(fb.last.ctx);}
 {int f=fb.flips; unsigned slept=testSleeps; unsigned leaked=fb.props["PresentPinsLeakedUnconfirmed"];
  pipe->free();
  // #676: the bounded wait runs, then an inert request replaces the armed flip so a later latch cannot call into
  // this freed pipe; the lease is carried to the replacing flip instead of being reported unlatched.
  CHECK_EQ(fb.flips,f+2); CHECK(!fb.last.ctx); CHECK_EQ(testSleeps-slept,102u);
  // Not yet confirmed: the pins stay wired (the gauge still holds them) and nothing was reported released.
  CHECK(!nub.live.empty()); CHECK(fb.props["PresentPinsLeakedUnconfirmed"]>=leaked);}
 // The replacing flip latching releases them through the carried lease, and the gauge returns to 0.
 fb.latch(); CHECK(nub.live.empty()); CHECK_EQ(fb.props["PresentPinsHeld"],0ull);
 CHECK(fb.props["PresentPinsReleased"]>0ull); CHECK_EQ(nub.refs,1); CHECK_EQ(fb.refs,1); CHECK(!fb.bound);
 for(int i=0;i<6;i++){CHECK_EQ(d[i].refs,1); CHECK_EQ(d[i].prepares,d[i].completes); CHECK_EQ(m[i].refs,1); CHECK_EQ(s[i].refs,1);}
}
// #841 VRR9: the present request a transaction carries, the stamps of the twin's latches, and the guards.
static void vrrCases(){
 IOSurface s; IOMemoryDescriptor d; IOMemoryMap m; uint8_t source[24]={};
 m.address=reinterpret_cast<uintptr_t>(source); m.length=24; d.length=24; d.mapping=&m; plane=&s; desc=&d;
 alignas(8) static uint8_t raw[0x200]; auto *tx=reinterpret_cast<IOAccelDisplayPipeTransaction2 *>(raw);
 auto limits=[&](uint64_t lo,uint64_t hi){std::memcpy(raw+0x128,&lo,8); std::memcpy(raw+0x130,&hi,8);};
 auto frame=[&](BigSurfDisplayPipe *pipe,Framebuffer &fb){CHECK_EQ(pipe->performTransaction(tx),0); CHECK(!pipe->isTransactionComplete(tx));
  fb.latch(); CHECK(pipe->isTransactionComplete(tx));};
 const uint64_t saveDirty=txDirty;
 // Without bigsurf-vrr: version 2, the timestamp never read, no readout, no stamp, whatever the transaction carries.
 {testFlipArg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; nub.state=1; CHECK(pipe->bindFramebuffer(&fb,&nub,false));
  txDirty=0x10100; txTimeStamp=5000; limits(3,4000); unsigned reads=timeStampReads; fb.answer=bsaccel::FlipPresent{0,0,0,0,1,2,0,10,20,5000};
  frame(pipe,fb); CHECK(fb.versions==std::vector<uint32_t>{2u}); CHECK_EQ(timeStampReads,reads); CHECK_EQ(pipe->vrrReports,0);
  CHECK(fb.propsStr.find("BigSurfAccelVRR")==fb.propsStr.end()); fb.latchInCall=true; pipe->free();}
 testVrrArg=1;
 // bigsurf-vrr=1 on 25G241: the request reaches the head; the twin's latch is reported once with Apple's five words.
 {auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; nub.state=1; CHECK(pipe->bindFramebuffer(&fb,&nub,false));
  CHECK(fb.propsStr["BigSurfAccelVRR"].find("abi 1 on 1 version 3 ")==0);
  txDirty=0x10100; txTimeStamp=5000; limits(3,4000); fb.answer=bsaccel::FlipPresent{0,0,0,0,1,2,0,1000,4000,5000};
  frame(pipe,fb); CHECK(fb.versions.back()==3u);
  CHECK_EQ(fb.asked.requested,5000ull); CHECK_EQ(fb.asked.minLines,3u); CHECK_EQ(fb.asked.maxLines,4000u); CHECK_EQ(fb.asked.limits,1u);
  CHECK_EQ(pipe->vrrReports,1); CHECK_EQ(pipe->vrrLast[0],1234ull); CHECK_EQ(pipe->vrrLast[1],2234ull); CHECK_EQ(pipe->vrrLast[2],5234ull);
  CHECK_EQ(pipe->vrrLast[3],0ull); CHECK_EQ(pipe->vrrLast[4],0ull);
  // The head's other answers: a requested time in the past and one beyond the frame's longest are still latched and
  // stamped; each is counted by what the head made of it.
  fb.answer=bsaccel::FlipPresent{0,0,0,0,1,3,0,1000,4000,0}; frame(pipe,fb);
  fb.answer=bsaccel::FlipPresent{0,0,0,0,1,4,0,1000,4000,900000}; frame(pipe,fb);
  CHECK_EQ(pipe->vrrReports,3);
  // A transaction without the dirty bits: no timestamp read, the raw limits not read (garbage there), no request.
  {txDirty=0; limits(0xaaaaaaaaaaaaaaaaull,0xaaaaaaaaaaaaaaaaull); unsigned reads=timeStampReads;
   fb.answer=bsaccel::FlipPresent{0,0,0,0,1,1,0,1000,4000,0}; frame(pipe,fb);
   CHECK_EQ(timeStampReads,reads); CHECK_EQ(fb.asked.requested,0ull); CHECK_EQ(fb.asked.limits,0u); CHECK_EQ(fb.asked.minLines,0u);
   CHECK_EQ(pipe->vrrReports,4);}
  // The mode switched from the twin to a fixed mode with a flip in flight: that flip latched on the twin and is stamped
  // once; the next flip, on the fixed mode (the head answers vrr 0), is not.
  {txDirty=0x100; fb.answer=bsaccel::FlipPresent{0,0,0,0,1,2,0,1000,4000,5000};
   CHECK_EQ(pipe->performTransaction(tx),0); fb.answer=bsaccel::FlipPresent{}; fb.latch(); CHECK(pipe->isTransactionComplete(tx));
   CHECK_EQ(pipe->vrrReports,5); frame(pipe,fb); CHECK_EQ(pipe->vrrReports,5);}
  const bsaccel::VrrReadout &v=*pipe->fState->vrr;   // the published text follows at its milestones
  CHECK_EQ(v.requests,5u); CHECK_EQ(v.limits,3u); CHECK_EQ(v.flips,5u); CHECK_EQ(v.outcome[0],1u); CHECK_EQ(v.outcome[1],1u);
  CHECK_EQ(v.outcome[2],2u); CHECK_EQ(v.outcome[3],1u); CHECK_EQ(v.outcome[4],1u); CHECK_EQ(v.stamps,5u);
  CHECK_EQ(v.onTime,2u); CHECK_EQ(v.early,1u); CHECK_EQ(v.late,0u);   // targets 5000, 5000 on time; 900000 early of 1234
  fb.answer=bsaccel::FlipPresent{0,0,0,0,1,2,0,1000,4000,5000};
  CHECK_EQ(pipe->performTransaction(tx),0); fb.latch(0); CHECK(pipe->isTransactionComplete(tx));
  CHECK_EQ(pipe->vrrReports,5); CHECK_EQ(v.stamps,5u); CHECK_EQ(v.early,1u);
  fb.latchInCall=true; pipe->free();}
 // A framebuffer before #841 refuses version 3: the flip is sent again as version 2, and so is every later one.
 {auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; nub.state=1; fb.maxFlipVersion=2; CHECK(pipe->bindFramebuffer(&fb,&nub,false));
  txDirty=0x100; frame(pipe,fb); frame(pipe,fb);
  CHECK((fb.versions==std::vector<uint32_t>{3u,2u,2u})); CHECK_EQ(pipe->vrrReports,0);
  CHECK(fb.propsStr["BigSurfAccelVRR"].find("abi 1 on 1 version 2 refused-v3 1 ")==0); fb.latchInCall=true; pipe->free();}
 // Another kernel build: the guard turns the feature off before any offset is read.
 {char saved[sizeof version]; std::memcpy(saved,version,sizeof version);
  std::snprintf(version,sizeof version,"Darwin Kernel Version 25.7.0; root:xnu-12377.181.1~1/RELEASE_X86_64"); version_minor=7;
  auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; nub.state=1; CHECK(pipe->bindFramebuffer(&fb,&nub,false));
  txDirty=0x10100; unsigned reads=timeStampReads; fb.answer=bsaccel::FlipPresent{0,0,0,0,1,2,0,10,20,5000}; frame(pipe,fb);
  CHECK(fb.versions==std::vector<uint32_t>{2u}); CHECK_EQ(timeStampReads,reads); CHECK_EQ(pipe->vrrReports,0);
  CHECK(fb.propsStr["BigSurfAccelVRR"].find("abi 0 on 0 version 2 ")==0); fb.latchInCall=true; pipe->free();
  std::memcpy(version,saved,sizeof version); version_minor=6;
  CHECK(!bsaccel::vrrAbiMatches(version,256,25,6,1)); CHECK(bsaccel::vrrAbiMatches(version,256,25,6,0));
  CHECK(!bsaccel::vrrAbiMatches(version,40,25,6,0)); CHECK(!bsaccel::vrrAbiMatches(nullptr,256,25,6,0));}
 testVrrArg=0; testFlipArg=0; txDirty=saveDirty; txTimeStamp=0; plane=nullptr; desc=nullptr;
}
// #100 D4 drag stage 1b / rest R4: with the trace window on, one GT read (limits) at the window's first event and
// none per flip; none with the trace off or on without a window (operation budget).
static void gtFreqCases(){
 IOSurface s[2]; IOMemoryDescriptor d[2]; IOMemoryMap m[2]; uint8_t source[24]={};
 for(int i=0;i<2;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 for(int mode=0;mode<3;mode++){
  const bool window=mode==2;
  testFlipArg=1; testTraceWindow=window; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
  CHECK(pipe->bindFramebuffer(&fb,&nub,mode>0)); testFlipArg=0; testTraceWindow=false;
  nub.state=1; fb.latchInCall=true;
  for(int i=0;i<3;i++){use(i&1); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));}
  CHECK_EQ(fb.flips,3); CHECK_EQ(nub.gtLimits,window?1:0);
  // A refused flip (and the refused RAM flip after its copy) reads nothing.
  fb.flipRc=kIOReturnUnsupported; use(0);
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx)); CHECK_EQ(fb.flips,5);
  CHECK_EQ(nub.gtLimits,window?1:0);
  fb.flipRc=0; pipe->free(); CHECK(nub.live.empty());
 }
}
// #989: a transaction whose surface has a scanout pin is announced to BigSurfXe's bridge with the pipe's slot, after
// the pin and before the fence wait. A head the bridge has not bound yet (NotReady) is asked again; a nub that does
// not know the call (BigSurfXe before #989) or refuses it is asked once and never again, and the pipe flips as before.
// A surface that is copied and a pipe without flips announce nothing.
static void announceCases(){
 IOSurface s[2]; IOMemoryDescriptor d[2]; IOMemoryMap m[2]; uint8_t source[24]={};
 for(int i=0;i<2;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 auto at=[&](const char *e){return std::find(events.begin(),events.end(),e)-events.begin();};
 {testFlipArg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx; nub.slot=2;
  CHECK(pipe->bindFramebuffer(&fb,&nub,false,2)); testFlipArg=0;
  nub.state=2; use(0); events.clear();
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.announces,1); CHECK_EQ(nub.arms,1); CHECK_EQ(fb.flips,0);
  CHECK(at("pin")<at("announce")); CHECK(at("announce")<at("arm")); CHECK(at("arm")<static_cast<long>(events.size()));
  nub.fire(); CHECK(!pipe->isTransactionComplete(&tx)); CHECK_EQ(fb.flips,1); fb.latch(); CHECK(pipe->isTransactionComplete(&tx));
  nub.announceRc=kIOReturnNotReady; nub.state=1; fb.latchInCall=true;
  for(int i=0;i<2;i++){CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));}
  CHECK_EQ(nub.announces,3); CHECK_EQ(fb.flips,3);
  nub.announceRc=kIOReturnUnsupported;
  for(int i=0;i<3;i++){CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));}
  CHECK_EQ(nub.announces,4); CHECK_EQ(fb.flips,6);
  nub.announceRc=0; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));
  CHECK_EQ(nub.announces,4); CHECK_EQ(fb.flips,7);
  pipe->free(); CHECK(nub.live.empty());}
 {testFlipArg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
  CHECK(pipe->bindFramebuffer(&fb,&nub,false)); testFlipArg=0;
  nub.pinRc=kIOReturnUnsupported; nub.state=1; use(1);
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.pins,1); CHECK_EQ(nub.announces,0); CHECK_EQ(fb.flips,0);
  pipe->free(); CHECK(nub.live.empty());}
 {auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
  CHECK(pipe->bindFramebuffer(&fb,&nub,false)); nub.state=1; use(0);
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(nub.announces,0); CHECK_EQ(nub.pins,0);
  pipe->free();}
}
// #343: bigsurf-present-trace-for sets the window's length and an event limit that holds 120 Hz for all of it; absent
// or out of range the window stays 90 s / 32768 events, and a trace without a window keeps 512. The longest
// transaction (fence armed, its pinned flip refused, the copy, the RAM flip and its latch) traces 9 events, inside the
// 10 per frame the limit is sized for.
static void traceWindowCases(){
 IOSurface s[2]; IOMemoryDescriptor d[2]; IOMemoryMap m[2]; uint8_t source[24]={};
 for(int i=0;i<2;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 struct Case{bool window; unsigned arg; unsigned limit; uint64_t lengthNs;};
 const Case cases[]={{false,300,512,0},{true,0,32768,90000000000ULL},{true,901,32768,90000000000ULL},
                     {true,300,360000,300000000000ULL},{true,900,1080000,900000000000ULL},{true,20,32768,20000000000ULL}};
 for(const Case &c:cases){
  testFlipArg=1; testTraceWindow=c.window; testTraceForArg=c.arg; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub;
  CHECK(pipe->bindFramebuffer(&fb,&nub,true)); testFlipArg=0; testTraceWindow=false; testTraceForArg=0;
  CHECK_EQ(pipe->fState->traceLimit,c.limit); CHECK_EQ(pipe->fState->traceEndNs-pipe->fState->traceStartNs,c.lengthNs);
  pipe->free();
 }
 testFlipArg=1; testTraceWindow=true; testTraceForArg=900; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
 CHECK(pipe->bindFramebuffer(&fb,&nub,true)); testFlipArg=0; testTraceWindow=false; testTraceForArg=0;
 fb.latchInCall=true; nub.state=1; use(0);
 CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(pipe->isTransactionComplete(&tx));   // the plane shows entry 0
 const unsigned before=pipe->fState->traceCount;
 fb.pinFlipRc=kIOReturnUnsupported; nub.state=2; use(1);
 CHECK_EQ(pipe->performTransaction(&tx),0); CHECK(!pipe->isTransactionComplete(&tx)); nub.fire();
 const int flips=fb.flips; CHECK(!pipe->isTransactionComplete(&tx)); CHECK_EQ(fb.flips,flips+2); CHECK(!fb.last.pin);
 CHECK(pipe->isTransactionComplete(&tx));   // the RAM flip latched inside its call
 CHECK_EQ(pipe->fState->traceCount-before,9u); CHECK(9u*120u*900u<=pipe->fState->traceLimit);
 fb.pinFlipRc=0; pipe->free(); CHECK(nub.live.empty());
}
// B1: two pipes on two framebuffers share the nub. A done on one framebuffer completes only that pipe's
// transaction, and the family's retirement on one pipe (its next perform) leaves the other's flip armed.
// #128 X5a: with bigsurf-depth10-test the pipe publishes, on its framebuffer, the format of each pin, flip and copy
// request with its result, and what the transactions carry; without it nothing is published (every other case).
static void formatProbeCases(){
 testFlipArg=1; testDepth10Arg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
 IOSurface s; IOMemoryDescriptor d; IOMemoryMap m; uint8_t source[24]={};
 m.address=reinterpret_cast<uintptr_t>(source); m.length=24; d.length=24; d.mapping=&m; plane=&s; desc=&d;
 CHECK(pipe->bindFramebuffer(&fb,&nub,false)); testFlipArg=0; testDepth10Arg=0;
 format=0x6c313072u; nub.state=0; txDirty=0x5; txOptions=0x2; txPostCsc=&tx;
 CHECK(pipe->performTransaction(&tx)==kIOReturnUnsupported);   // the double copies BGRA only
 CHECK(fb.requests=="pin 'l10r' ok=1 refused=0; copy 'l10r' ok=0 refused=1; tx=1 dirty=0x5 options=0x2 precsc=0 postcsc=1 dropped=0 matrix-changes=0 matrix="+std::string(96,'0'));
 // A second refused copy: no new row, and a count of 2 is published.
 txMatrix.bytes[0]=0x3f;txMatrix.bytes[1]=0x80;
 int before=fb.publishes; CHECK(pipe->performTransaction(&tx)==kIOReturnUnsupported); CHECK(fb.publishes>before);
 CHECK(fb.requests.find("copy 'l10r' ok=0 refused=2; ")!=std::string::npos);
 // #128 X6b: a new colour matrix is recorded with the transaction that carried it.
 CHECK(fb.requests.find("matrix-changes=1 matrix=3f800000")!=std::string::npos);
 format=bsaccel::kBGRA; txDirty=0; txOptions=0; txPostCsc=nullptr; txMatrix={};
 pipe->free(); CHECK(nub.live.empty());
}
// #604: with bigsurf-gamma=1 a transaction with dirty bit 0x80 sends its post-gamma table to the framebuffer as
// 3 x 1024 16-bit entries once per change; without the switch, or without the bit, nothing is read or sent.
// #676 B: the readouts and the two allocation-failure paths. PresentPinsHeld is a gauge that returns to 0 when a
// latch releases the pins; Released and LeakedUnconfirmed only grow. A failed node allocation at pin time means no
// pin (the copy path carries the frame); a failed lease allocation keeps the pins held and counted. Neither path
// ever unpins without a latch.
static void pinQuarantineCases(){
 testFlipArg=1; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub; TestTransaction tx;
 IOSurface s[6]; IOMemoryDescriptor d[6]; IOMemoryMap m[6]; uint8_t source[24]={};
 for(int i=0;i<6;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 auto at=[&](const char *k){return fb.props.count(k)?fb.props[k]:0ull;};
 CHECK(pipe->bindFramebuffer(&fb,&nub,false)); testFlipArg=0; fb.latchInCall=false; nub.state=1;
 CHECK_EQ(at("PresentPinsHeld"),0ull); CHECK_EQ(at("PresentPinsReleased"),0ull); CHECK_EQ(at("PresentPinsLeakedUnconfirmed"),0ull);
 // Four entries, six surfaces: the evictions hand pins over, and the flips stay armed until a latch.
 for(int i=0;i<6;i++){ use(i); CHECK_EQ(pipe->performTransaction(&tx),0); }
 CHECK(at("PresentPinsHeld")>0ull);              // the gauge holds what the evictions handed over
 const unsigned long long heldBefore=at("PresentPinsHeld"); const size_t liveBefore=nub.live.size();
 CHECK(liveBefore>0);                            // and those pins are still wired: nothing was released early
 // A latch confirms the armed flip's target is live: the lease releases its pins, the gauge falls by them, the total
 // grows by them, and the leak total does not move.
 {const unsigned long long releasedBefore=at("PresentPinsReleased"), leakedBefore=at("PresentPinsLeakedUnconfirmed");
  fb.latch();
  CHECK_EQ(at("PresentPinsLeakedUnconfirmed"),leakedBefore);
  CHECK(at("PresentPinsReleased")>releasedBefore);
  CHECK_EQ(at("PresentPinsReleased")-releasedBefore,heldBefore);
  CHECK_EQ(at("PresentPinsHeld"),0ull);
  CHECK(nub.live.size()<liveBefore);}
 // A lease that cannot be allocated keeps its pins held, counts them leaked and never unpins them.
 use(0); CHECK_EQ(pipe->performTransaction(&tx),0); use(1); CHECK_EQ(pipe->performTransaction(&tx),0);
 use(5); CHECK_EQ(pipe->performTransaction(&tx),0); use(4); CHECK_EQ(pipe->performTransaction(&tx),0);
 CHECK(at("PresentPinsHeld")>0ull);
 {testAllocFail=1; const size_t live=nub.live.size(); use(2); CHECK_EQ(pipe->performTransaction(&tx),0);
  CHECK_EQ(nub.live.size(),live);                // nothing released by the failure
  testAllocFail=0;}
 CHECK(at("PresentPinsLeakedUnconfirmed")>0ull);  // and the loss is counted
 // #676 R19: the first pin left unconfirmed names itself once — address, bytes, class — and later leaks do not
 // overwrite it.
 CHECK(fb.propsStr.count("PresentPinsLeakedFirst")==1);
 {const std::string first=fb.propsStr["PresentPinsLeakedFirst"];
  CHECK(first.rfind("0x",0)==0 && first.size()>2); CHECK(first.find(":24:scanout")!=std::string::npos);}
 {testAllocFail=1; use(3); CHECK_EQ(pipe->performTransaction(&tx),0); testAllocFail=0;}
 CHECK(fb.propsStr.count("PresentPinsLeakedFirst")==1);   // a second leak leaves the record alone
 pipe->free(); fb.latchInCall=false;
}

static void gammaCases(){
 auto run=[](bool on,auto body){testFlipArg=0; testGammaArg=on?1:0; auto *pipe=new BigSurfDisplayPipe; Framebuffer fb; Nub nub;
  TestTransaction tx; IOSurface s; IOMemoryDescriptor d; IOMemoryMap m; uint8_t source[24]={};
  m.address=reinterpret_cast<uintptr_t>(source); m.length=24; d.length=24; d.mapping=&m; plane=&s; desc=&d;
  CHECK(pipe->bindFramebuffer(&fb,&nub,false)); testGammaArg=0; body(pipe,fb,tx); txDirty=0; txGammaTable=false; txGamma.clear();
  pipe->free();};
 auto ramp=[](unsigned n,float red,float blue){txGamma.clear();for(unsigned i=0;i<n;i++){float x=n>1?float(i)/float(n-1):1.f;
  txGamma.push_back({x*red,x,x*blue});}txGammaTable=true;};
 run(false,[&](BigSurfDisplayPipe *pipe,Framebuffer &fb,IOAccelDisplayPipeTransaction2 &tx){
  ramp(1024,1.f,0.5f); txDirty=0x80; gammaReads=0; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,0); CHECK_EQ(gammaReads,0);
  CHECK(fb.requests.empty());});
 run(true,[&](BigSurfDisplayPipe *pipe,Framebuffer &fb,IOAccelDisplayPipeTransaction2 &tx){
  ramp(1024,1.f,0.5f); txDirty=0x41; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,0);   // no 0x80
  txDirty=0xc1; gammaReads=0; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,1); CHECK(gammaReads<=2048);
  CHECK_EQ(fb.gamma.version,1u); CHECK_EQ(fb.gamma.entries,1024u);
  CHECK_EQ(fb.gamma.lut[1023],0xffffu); CHECK_EQ(fb.gamma.lut[1024+1023],0xffffu); CHECK_EQ(fb.gamma.lut[2048+1023],32768u);
  CHECK_EQ(fb.gamma.lut[0],0u); CHECK_EQ(fb.gamma.lut[511],uint16_t(511.0/1023*65535+0.5));
  // the same table again: nothing sent; a changed one: sent
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,1);
  CHECK(fb.requests.find("postgamma=1 same=1 refused=0 missing=0")!=std::string::npos);
  ramp(1024,1.f,0.25f); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,2); CHECK_EQ(fb.gamma.lut[2048+1023],16384u);
  // 256 entries resampled to 1024, out-of-range values clamped
  ramp(256,2.f,-1.f); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,3);
  CHECK_EQ(fb.gamma.lut[1023],0xffffu); CHECK_EQ(fb.gamma.lut[2048+1023],0u); CHECK_EQ(fb.gamma.lut[1024+1023],0xffffu);
  CHECK_EQ(fb.gamma.lut[1024],0u); CHECK(fb.gamma.lut[1024+512]>32700 && fb.gamma.lut[1024+512]<32900);
  // a refusal is retried with the next transaction; count 0 is off; no table keeps the last
  fb.gammaRc=kIOReturnUnsupported; ramp(1024,1.f,0.75f); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,4);
  fb.gammaRc=0; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,5);
  txGamma.clear(); CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,6); CHECK_EQ(fb.gamma.entries,0u);
  CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,6);
  txGammaTable=false; CHECK_EQ(pipe->performTransaction(&tx),0); CHECK_EQ(fb.gammaCalls,6);
  CHECK(fb.requests.find("refused=1 missing=1")!=std::string::npos);});
}
static void twoPipeCases(){
 testFlipArg=1; auto *a=new BigSurfDisplayPipe, *b=new BigSurfDisplayPipe; Framebuffer fa, fb; Nub nub;
 CHECK(a->bindFramebuffer(&fa,&nub,false)); CHECK(b->bindFramebuffer(&fb,&nub,false)); testFlipArg=0;
 CHECK(fa.bound==&nub && fb.bound==&nub);
 TestTransaction ta, ta2, ta3, tb; IOSurface s[3]; IOMemoryDescriptor d[3]; IOMemoryMap m[3]; uint8_t source[24]={};
 for(int i=0;i<3;i++){m[i].address=reinterpret_cast<uintptr_t>(source);m[i].length=24;d[i].length=24;d[i].mapping=&m[i];}
 auto use=[&](int i){plane=&s[i];desc=&d[i];};
 nub.state=1;
 use(0); CHECK_EQ(a->performTransaction(&ta),0); CHECK_EQ(fa.flips,1); CHECK(fa.last.done);
 use(1); CHECK_EQ(b->performTransaction(&tb),0); CHECK_EQ(fb.flips,1); CHECK(fb.last.done); CHECK(fa.last.ctx!=fb.last.ctx);
 CHECK(!a->isTransactionComplete(&ta)); CHECK(!b->isTransactionComplete(&tb));
 fa.latch(); CHECK(a->isTransactionComplete(&ta)); CHECK(!b->isTransactionComplete(&tb)); CHECK(fb.last.done);
 use(2); CHECK_EQ(a->performTransaction(&ta2),0); CHECK_EQ(fa.flips,2);
 use(0); CHECK_EQ(a->performTransaction(&ta3),0); CHECK_EQ(fa.flips,3); CHECK(!a->isTransactionComplete(&ta2));
 CHECK_EQ(fb.flips,1); CHECK(fb.last.done); CHECK(!b->isTransactionComplete(&tb)); CHECK(!a->isTransactionComplete(&ta3));
 fb.latch(); CHECK(b->isTransactionComplete(&tb)); CHECK(!a->isTransactionComplete(&ta3));
 fa.latch(); CHECK(a->isTransactionComplete(&ta3));
 fa.latchInCall=fb.latchInCall=true; a->free(); CHECK(!fa.bound && fb.bound==&nub); b->free(); CHECK(!fb.bound);
 CHECK(nub.live.empty()); CHECK_EQ(nub.unpins,nub.pins);
 for(int i=0;i<3;i++){CHECK_EQ(d[i].refs,1); CHECK_EQ(d[i].prepares,d[i].completes); CHECK_EQ(s[i].refs,1);}
}
// #754 R19 production state, boundary wiring and bounded work (no formatter assertions).
static unsigned frameMarks=0; static uint64_t frameTick=0;
static void frameMarked(uint32_t kind,uint64_t tick){CHECK_EQ(kind,1u);++frameMarks;frameTick=tick;}
static void markBoundaryCases(){
 bsaccel::MarkBoundary d{};
 CHECK_EQ(d.record(false,true,91,true,0xff,1),0u);
 CHECK_EQ(d.transactions,1u);CHECK_EQ(d.skipped,1u);CHECK_EQ(d.marked,0u);CHECK_EQ(d.count,0u);
 CHECK_EQ(d.record(true,true,91,true,0,2),0u);
 CHECK_EQ(d.record(true,true,91,false,0x8000000000000000ULL,4),1u);
 CHECK_EQ(d.record(true,false,0,true,0,5),0u);
 CHECK_EQ(d.record(true,false,0,true,1,6),0u);
 CHECK_EQ(d.record(true,false,0,false,2,7),0u);
 CHECK_EQ(d.record(true,false,0,false,0,8),0u);
 CHECK_EQ(d.marked,6u);CHECK_EQ(d.withSurface,2u);CHECK_EQ(d.withoutSurface,4u);
 CHECK_EQ(d.noSurfaceResource,2u);CHECK_EQ(d.noSurfaceNoResourceDirty,1u);CHECK_EQ(d.noSurfaceNoResourceClean,1u);
 CHECK_EQ(d.dirtyZero,3u);CHECK_EQ(d.dirtyNonzero,3u);CHECK_EQ(d.dirtyOr,0x8000000000000003ULL);
 CHECK_EQ(d.firstTick,2u);CHECK_EQ(d.lastTick,8u);CHECK_EQ(d.surfaces[0].id,91u);
 CHECK_EQ(d.surfaces[0].marks,2u);CHECK_EQ(d.surfaces[0].firstTick,2u);CHECK_EQ(d.surfaces[0].lastTick,4u);
 bsaccel::MarkBoundary copy{};CHECK_EQ(d.snapshot(copy),sizeof d);CHECK(sizeof d<=1024u);CHECK_EQ(copy.surfaces[0].marks,2u);
 // ID 0 is retained when the plane is nonnull, never confused with an absent plane.
 CHECK(d.record(true,true,0,false,0,9)<=d.capacity);CHECK_EQ(d.surfaces[1].id,0u);
 for(unsigned i=2;i<d.capacity;++i)CHECK(d.record(true,true,100+i,false,0,10+i)<=d.capacity);
 CHECK_EQ(d.count,d.capacity);
 CHECK(d.record(true,true,91,false,0,100)<=d.capacity); // refresh 91, then evict ID 0
 CHECK_EQ(d.record(true,true,999,false,0,101),d.capacity);
 CHECK_EQ(d.evictedIDs,1u);CHECK_EQ(d.evictedMarks,1u);CHECK_EQ(d.surfaces[1].id,999u);
 CHECK_EQ(d.record(true,true,0,false,0,102),d.capacity); // reuse starts a new retained span
 CHECK_EQ(d.evictedIDs,2u);CHECK_EQ(d.evictedMarks,2u);
 bool found=false;for(const auto &s:d.surfaces)if(s.id==0){found=true;CHECK_EQ(s.firstTick,102u);CHECK_EQ(s.marks,1u);}CHECK(found);
 d.transactions=UINT64_MAX;d.marked=UINT64_MAX;d.withSurface=UINT64_MAX;d.surfaces[0].marks=UINT64_MAX;
 CHECK(d.record(true,true,91,false,0,103)<=d.capacity);CHECK(d.saturated);
 CHECK_EQ(d.transactions,UINT64_MAX);CHECK_EQ(d.marked,UINT64_MAX);CHECK_EQ(d.withSurface,UINT64_MAX);CHECK_EQ(d.surfaces[0].marks,UINT64_MAX);
 d.evictedMarks=UINT64_MAX;CHECK_EQ(d.record(true,true,1000,false,0,104),d.capacity);CHECK_EQ(d.evictedMarks,UINT64_MAX);

 // Drive the actual performTransaction boundary, including a marked unsupported resource and no-memory surface.
 auto *pipe=new BigSurfDisplayPipe;Framebuffer fb;Nub nub;TestTransaction tx;IOSurface s;OSObject r;
 testFlipArg=0;plane=nullptr;resource=nullptr;txDirty=0;desc=nullptr;
 CHECK(pipe->bindFramebuffer(&fb,&nub,false));auto *readout=pipe->fState->marks;CHECK(readout);
 bsp::Link link{bsp::LinkVersion,sizeof(bsp::Link),frameMarked,0,0,{},{}};
 gPowerLinkLooked=1;gPowerLink=&link;frameMarks=0;
 const unsigned allocs=testAllocations; const int publishes=fb.publishes;
 planeReads=resourceReads=dirtyReads=idReads=0;
 CHECK_EQ(pipe->performTransaction(nullptr),kIOReturnBadArgument);
 readout->snapshot(copy);CHECK_EQ(copy.transactions,0u);
 CHECK_EQ(pipe->performTransaction(&tx),kIOReturnSuccess);
 resource=&r;txDirty=4;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnUnsupported);
 plane=&s;surfaceID=673;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnNoMemory);
 surfaceID=674;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnNoMemory);
 plane=nullptr;resource=nullptr;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnSuccess);
 txDirty=0;link.mark=nullptr;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnSuccess);
 gPowerLink=nullptr;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnSuccess);
 readout->snapshot(copy);
 CHECK_EQ(copy.transactions,7u);CHECK_EQ(copy.skipped,2u);CHECK_EQ(copy.marked,5u);CHECK_EQ(frameMarks,5u);
 CHECK_EQ(copy.withSurface,2u);CHECK_EQ(copy.withoutSurface,3u);CHECK_EQ(copy.noSurfaceResource,1u);
 CHECK_EQ(copy.noSurfaceNoResourceDirty,1u);CHECK_EQ(copy.noSurfaceNoResourceClean,1u);
 CHECK_EQ(copy.surfaces[0].id,673u);CHECK_EQ(copy.surfaces[1].id,674u);CHECK_EQ(copy.lastTick,frameTick);
 CHECK_EQ(planeReads,7u);CHECK_EQ(resourceReads,7u);CHECK_EQ(dirtyReads,7u);CHECK_EQ(idReads,2u);
 CHECK_EQ(testAllocations,allocs);CHECK_EQ(fb.publishes,publishes);
 // A retained registry readout stays usable after the pipe and its property are removed.
 readout->retain();pipe->free();CHECK(!fb.markProperty);readout->snapshot(copy);CHECK_EQ(copy.marked,5u);
 // Concurrent readers copy only owned storage; presentation updates stay bounded under its short lock.
 std::thread writer([&]{for(unsigned i=0;i<1000;++i)readout->record(true,true,81,false,0,1000+i);});
 for(unsigned i=0;i<1000;++i){readout->snapshot(copy);CHECK_EQ(copy.marked,copy.withSurface+copy.withoutSurface);}
 writer.join();readout->snapshot(copy);CHECK_EQ(copy.marked,1005u);readout->release();
 plane=nullptr;resource=nullptr;surfaceID=7;gPowerLink=nullptr;gPowerLinkLooked=0;
}
static void feedbackCases(){
 testFlipArg=1;
 auto *pipe=new BigSurfDisplayPipe;
 Framebuffer fb; Nub nub; nub.state=1;
 TestTransaction tx;
 IOSurface s; IOMemoryDescriptor d; IOMemoryMap m; uint8_t source[24]={};
 m.address=reinterpret_cast<uintptr_t>(source); m.length=24; d.length=24; d.mapping=&m;
 plane=&s; desc=&d;
 CHECK(static_cast<void *>(tx.family)==static_cast<void *>(&tx));
 CHECK(pipe->bindFramebuffer(&fb,&nub,false));
 auto *readout=pipe->fState->feedback;
 CHECK(readout);
 auto start=[&](uint32_t id,uint64_t ref) {
  familyField<uint32_t>(&tx,0x54)=id;
  familyField<uint64_t>(&tx,0x158)=ref;
  familyField<uint64_t>(&tx,0x170)=0;
  CHECK_EQ(pipe->performTransaction(&tx),kIOReturnSuccess);
 };
 auto latch=[&]{
  CHECK(!pipe->isTransactionComplete(&tx));
  CHECK_EQ(familyField<uint64_t>(&tx,0x170),0u);
  fb.latch();
  CHECK(pipe->isTransactionComplete(&tx));
  CHECK_EQ(familyField<uint64_t>(&tx,0x170),1234u);
 };
 start(0,1); latch(); // ID zero is valid.
 CHECK_EQ(readout->snapshot().flipped,0u); // Family hasn't published its result yet.
 familyField<uint32_t>(pipe,0x2e8)=0;
 start(1,1); latch();
 CHECK_EQ(readout->snapshot().delivered,1u);
 familyField<uint32_t>(pipe,0x2e8)=1;
 familyField<int32_t>(pipe,0x2ec)=-1;
 start(1,0); latch(); // Same ID still in history, but the next transaction has no reference.
 plane=nullptr;
 start(2,1);
 CHECK(pipe->isTransactionComplete(&tx));
 CHECK_EQ(familyField<uint64_t>(&tx,0x170),0u); // Copy keeps the family's timestamp.
 const auto totals=readout->snapshot();
 CHECK_EQ(totals.delivered,1u); CHECK_EQ(totals.sendFailed,1u); CHECK_EQ(totals.lastSendError,-1);
 CHECK_EQ(totals.unsent,1u); CHECK_EQ(totals.noRef,1u); CHECK_EQ(totals.repeatSurface,2u);
 CHECK_EQ(totals.flipped,3u); CHECK_EQ(totals.lastLatchTick,1234u);
 fb.latchInCall=true; pipe->free();
 plane=nullptr; desc=nullptr; testFlipArg=0;
}
int main(){
 feedbackCases();
 markBoundaryCases();
 auto *pipe=new BigSurfDisplayPipe; TestTransaction tx; IOSurface surfaces[6]; IOMemoryDescriptor descriptors[7]; IOMemoryMap maps[7];
 Framebuffer fb; std::memset(fb.data,0xa5,sizeof fb.data); uint8_t source[24]={1,2,3,4,5,6,7,8,9,9,9,9,11,12,13,14,15,16,17,18,9,9,9,9};
 for(int i=0;i<7;i++){maps[i].address=reinterpret_cast<uintptr_t>(source);maps[i].length=24;descriptors[i].length=24;descriptors[i].mapping=&maps[i];}
 plane=&surfaces[0];desc=&descriptors[0];
 Nub nub; CHECK(!pipe->bindFramebuffer(&fb,nullptr,false)); CHECK(pipe->bindFramebuffer(&fb,&nub,false)); CHECK(!pipe->bindFramebuffer(&fb,&nub,false));
 CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->signals,1);CHECK(pipe->isTransactionComplete(&tx));CHECK(!pipe->isTransactionComplete(&tx));
 const uint8_t expected[20]={1,2,3,4,5,6,7,8,0xa5,0xa5,11,12,13,14,15,16,17,18,0xa5,0xa5}; CHECK(std::memcmp(fb.data,expected,sizeof expected)==0);
 source[0]=42; CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(fb.data[0],42);CHECK_EQ(descriptors[0].prepares,1);CHECK_EQ(descriptors[0].completes,0);
 for(int i=1;i<4;i++){plane=&surfaces[i];desc=&descriptors[i];CHECK_EQ(pipe->performTransaction(&tx),0);}
 plane=&surfaces[0];desc=&descriptors[0];CHECK_EQ(pipe->performTransaction(&tx),0);
 plane=&surfaces[4];desc=&descriptors[4];CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(descriptors[1].completes,1);CHECK_EQ(descriptors[0].completes,0);
 plane=&surfaces[0];desc=&descriptors[5];CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(descriptors[0].completes,1);CHECK_EQ(descriptors[5].prepares,1);
 plane=&surfaces[5];desc=&descriptors[6];descriptors[6].prep=9;{int before=pipe->signals;CHECK_EQ(pipe->performTransaction(&tx),9);CHECK_EQ(pipe->signals,before);}CHECK_EQ(descriptors[6].completes,0);descriptors[6].prep=0;descriptors[6].mapping=nullptr;CHECK_EQ(pipe->performTransaction(&tx),kIOReturnVMError);CHECK_EQ(descriptors[6].completes,0);
 plane=&surfaces[0];desc=&descriptors[5];fb.block=true;
 std::thread callback([&]{CHECK_EQ(pipe->performTransaction(&tx),0);});
 {std::unique_lock<std::mutex> lock(fb.barrier);fb.cv.wait(lock,[&]{return fb.entered;});}
 std::atomic<bool> stopped{false}; std::thread stopper([&]{fb.stop();stopped=true;});
 CHECK(!stopped.load()); {std::lock_guard<std::mutex> lock(fb.barrier);fb.resume=true;} fb.cv.notify_all();callback.join();stopper.join();
 CHECK(stopped.load()); CHECK_EQ(pipe->performTransaction(&tx),kIOReturnNotAttached);fb.ready=true;fb.block=false;
 // Write fence: states 0 and 1 and a rejecting nub copy at once (line above); state 2 defers to isTransactionComplete.
 TestTransaction tx2; nub.state=1;
 {int s=pipe->signals,c=fb.calls;CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->signals,s+1);CHECK_EQ(fb.calls,c+1);CHECK(pipe->isTransactionComplete(&tx));}
 nub.state=2;nub.rc=kIOReturnUnsupported;
 {int s=pipe->signals,c=fb.calls;CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->signals,s+1);CHECK_EQ(fb.calls,c+1);CHECK(pipe->isTransactionComplete(&tx));}
 nub.rc=0; int arms=nub.arms;
 {source[0]=77;int s=pipe->signals,c=fb.calls;CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->signals,s);CHECK_EQ(fb.calls,c);
  CHECK(!pipe->isTransactionComplete(&tx));CHECK(!pipe->isTransactionComplete(&tx));CHECK_EQ(fb.calls,c);CHECK_EQ(nub.ends,0);
  nub.fire();CHECK_EQ(pipe->signals,s+1);CHECK_EQ(fb.calls,c);
  CHECK(pipe->isTransactionComplete(&tx));CHECK_EQ(fb.calls,c+1);CHECK_EQ(fb.data[0],77);CHECK_EQ(nub.ends,1);
  int fallback=pipe->fallbackCalls;CHECK(!pipe->isTransactionComplete(&tx));CHECK_EQ(pipe->fallbackCalls,fallback+1);CHECK_EQ(fb.calls,c+1);}
 nub.fireInArm=true;
 {int s=pipe->signals,c=fb.calls;CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->signals,s+1);CHECK_EQ(fb.calls,c);
  CHECK(pipe->isTransactionComplete(&tx));CHECK_EQ(fb.calls,c+1);CHECK_EQ(nub.ends,2);}
 nub.fireInArm=false;
 // The family retired a pending transaction itself: the next perform ends the stale wait, the old frame is never copied.
 {int c=fb.calls;CHECK_EQ(pipe->performTransaction(&tx),0);CHECK_EQ(pipe->performTransaction(&tx2),0);CHECK_EQ(nub.ends,3);CHECK_EQ(fb.calls,c);
  CHECK(!pipe->isTransactionComplete(&tx));CHECK(!pipe->isTransactionComplete(&tx2));nub.fire();
  CHECK(pipe->isTransactionComplete(&tx2));CHECK_EQ(fb.calls,c+1);CHECK_EQ(nub.ends,4);}
 // A failed copy in the deferred path drops the frame and still retires the transaction.
 {CHECK_EQ(pipe->performTransaction(&tx),0);fb.stop();nub.fire();int c=fb.calls;CHECK(pipe->isTransactionComplete(&tx));CHECK_EQ(fb.calls,c+1);CHECK_EQ(nub.ends,5);fb.ready=true;}
 CHECK_EQ(nub.arms,arms+5);CHECK(!nub.armed);
 // Legacy swap: the back buffer reaches the framebuffer at its own pitch only when the destination is
 // the pipe's framebuffer resource (+0xe0); resource and memory fields at the family offsets.
 struct alignas(8) Raw { uint8_t bytes[0x180]={}; };
 Raw back, fbResource, other, memory; IOMemoryDescriptor swapDescriptor; IOMemoryMap swapMap;
 uint8_t backPixels[24]={21,22,23,24,25,26,27,28,0,0,0,0,31,32,33,34,35,36,37,38,0,0,0,0};
 swapMap.address=reinterpret_cast<uintptr_t>(backPixels);swapMap.length=24;swapDescriptor.length=24;swapDescriptor.mapping=&swapMap;
 auto put=[](void *base,size_t offset,auto value){std::memcpy(static_cast<uint8_t *>(base)+offset,&value,sizeof value);};
 IOMemoryDescriptor *swapPointer=&swapDescriptor; put(memory.bytes,0xd0,swapPointer); uint8_t *memoryPointer=memory.bytes; put(back.bytes,0x88,memoryPointer);
 put(back.bytes,0xb0,uint16_t(2));put(back.bytes,0xb2,uint16_t(2));put(back.bytes,0xb8,uint64_t(12));put(back.bytes,0xd8,uint16_t(4));
 auto *fbPointer=reinterpret_cast<IOAccelResource2 *>(fbResource.bytes); put(pipe,0xe0,fbPointer);
 std::memset(fb.data,0xa5,sizeof fb.data); int before=fb.calls;
 pipe->copySwap(reinterpret_cast<IOAccelResource2 *>(back.bytes),reinterpret_cast<IOAccelResource2 *>(other.bytes)); CHECK_EQ(fb.calls,before);
 pipe->copySwap(reinterpret_cast<IOAccelResource2 *>(back.bytes),fbPointer); pipe->copySwap(reinterpret_cast<IOAccelResource2 *>(back.bytes),fbPointer);
 const uint8_t swapped[20]={21,22,23,24,25,26,27,28,0xa5,0xa5,31,32,33,34,35,36,37,38,0xa5,0xa5};
 CHECK_EQ(fb.calls,before+2); CHECK(std::memcmp(fb.data,swapped,sizeof swapped)==0); CHECK_EQ(swapMap.refs,1);
 // free while armed: End precedes the base free, and a perform inside the base free copies without arming.
 nub.state=2;CHECK_EQ(pipe->performTransaction(&tx),0);arms=nub.arms;events.clear();
 IOAccelLegacyDisplayPipe::duringFree=&tx;pipe->free();IOAccelLegacyDisplayPipe::duringFree=nullptr;
 CHECK_EQ(nub.ends,6);CHECK_EQ(nub.arms,arms);CHECK(!nub.armed);CHECK(!events.empty() && events[0]=="end");
 {bool copied=false;for(auto &e:events) if(e=="endpoint") copied=true;CHECK(copied);}CHECK_EQ(nub.refs,1);
 for(auto &d:descriptors) CHECK_EQ(d.refs,1); for(auto &m:maps) CHECK_EQ(m.refs,1); for(auto &surface:surfaces) CHECK_EQ(surface.refs,1);CHECK_EQ(fb.refs,1);
 for(int i=0;i<6;i++) CHECK_EQ(descriptors[i].prepares,descriptors[i].completes);
 CHECK_EQ(swapDescriptor.refs,1); CHECK_EQ(swapMap.refs,1);
 bsaccel::CopyRequest q{1,bsaccel::kBGRA,source,24,2,2,12};bsaccel::CopyDestination d{fb.data,sizeof fb.data,2,2,10};
 q.width=std::numeric_limits<uint64_t>::max();CHECK(!bsaccel::copyScanout(q,d));
 // Tightly packed frames copy all active bytes while preserving both outer guards.
 const uint8_t packedSource[] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
 std::array<uint8_t,20> packedOut; packedOut.fill(0xa5);
 const std::array<uint8_t,20> packedExpected = {0xa5,0xa5,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,0xa5,0xa5};
 bsaccel::CopyRequest packed{1,bsaccel::kBGRA,packedSource,sizeof packedSource,2,2,8};
 bsaccel::CopyDestination packedTarget{packedOut.data()+2,16,2,2,8};
 CHECK(bsaccel::copyScanout(packed,packedTarget)); CHECK(packedOut==packedExpected);
 // Independent full-buffer oracle and rejection matrix; preserve outer guards and padding.
 std::array<uint8_t,48> src{}, dst{}, expectedBuffer{};
 for(size_t i=0;i<src.size();++i) src[i]=static_cast<uint8_t>(i+1);
 dst.fill(0xa5); expectedBuffer=dst;
 for(size_t y=0;y<2;++y) for(size_t x=0;x<8;++x) expectedBuffer[4+y*11+x]=src[3+y*13+x];
 bsaccel::CopyRequest valid{1,bsaccel::kBGRA,src.data()+3,21,2,2,13};
 bsaccel::CopyDestination target{dst.data()+4,19,2,2,11};
 CHECK(bsaccel::copyScanout(valid,target)); CHECK(dst==expectedBuffer);
 auto reject=[&](bsaccel::CopyRequest a, bsaccel::CopyDestination b) { dst.fill(0xa5); auto before=dst; CHECK(!bsaccel::copyScanout(a,b)); CHECK(dst==before); };
 auto a=valid; auto b=target;
 a.width=0; reject(a,b); a=valid; a.height=0; reject(a,b);
 a=valid; a.width=3; reject(a,b); a=valid; a.height=3; reject(a,b);
 a=valid; a.pitch=7; reject(a,b); a=valid; b=target; b.pitch=7; reject(a,b);
 a=valid; b=target; a.sourceBytes=20; reject(a,b); a=valid; b.bytes=18; reject(a,b);
 a=valid; b=target; a.width=std::numeric_limits<uint64_t>::max(); reject(a,b);
 a=valid; b=target; a.height=b.height=3; a.pitch=std::numeric_limits<uint64_t>::max(); reject(a,b);
 a=valid; b=target; a.height=b.height=3; b.pitch=std::numeric_limits<uint64_t>::max(); reject(a,b);
 // #128 X5b-2: rows are width x bytesPerPixel; 'l10r' copies as 'BGRA' does, 'RGhA' moves 8-byte pixels,
 // pixels of two sizes or an unknown format are refused without writing.
 {
  std::array<uint8_t,80> wide{}, out{}, want{};
  for(size_t i=0;i<wide.size();++i) wide[i]=static_cast<uint8_t>(i+1);
  out.fill(0xa5); want=out;
  for(size_t y=0;y<2;++y) for(size_t x=0;x<16;++x) want[3+y*19+x]=wide[1+y*21+x];
  bsaccel::CopyRequest half{1,bsaccel::kRGhA,wide.data()+1,37,2,2,21};
  bsaccel::CopyDestination halfTarget{out.data()+3,35,2,2,19,bsaccel::kRGhA};
  CHECK(bsaccel::copyScanout(half,halfTarget)); CHECK(out==want);
  out.fill(0xa5); auto before=out; auto h=half; h.sourceBytes=36;
  CHECK(!bsaccel::copyScanout(h,halfTarget)); CHECK(out==before);   // the 8-byte rows do not fit
  auto small=halfTarget; small.pitch=15; CHECK(!bsaccel::copyScanout(half,small)); CHECK(out==before);
  auto into4=halfTarget; into4.format=bsaccel::kL10R; CHECK(!bsaccel::copyScanout(half,into4)); CHECK(out==before);
  a=valid; b=target; a.format=bsaccel::kRGhA; reject(a,b);       // 8-byte pixels into a 4-byte head buffer
  a=valid; a.format=0x77333072u; reject(a,b);                     // 'w30r': no head scans it out
  a=valid; b=target; a.format=bsaccel::kL10R; b.format=bsaccel::kL10R;
  dst.fill(0xa5); CHECK(bsaccel::copyScanout(a,b)); CHECK(dst==expectedBuffer);
  CHECK_EQ(bsaccel::bytesPerPixel(bsaccel::kBGRA),4u); CHECK_EQ(bsaccel::bytesPerPixel(bsaccel::kRGhA),8u);
 }
 flipCases();
 vrrCases();
 twoPipeCases();
 gtFreqCases();
 announceCases();
 traceWindowCases();
 formatProbeCases();
 pinQuarantineCases();
 gammaCases();
 
std::puts("cases: callback-cleanup full-buffer unequal-pitch boundaries completion endpoint-gate legacy-swap write-fence flip gt-freq trace-window format-probe vrr-present");
 return finishSuite("accel-presentation");
}
