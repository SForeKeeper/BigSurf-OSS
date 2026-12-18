#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#define OSDynamicCast(T,p) dynamic_cast<T*>(p)
#define OSSafeReleaseNULL(p) do { if(p){(p)->release();(p)=nullptr;} } while(0)
struct OSObject {int refs=1; virtual ~OSObject()=default; void retain(){refs++;} virtual void release(){refs--;}};
static OSObject truth; static OSObject *kOSBooleanTrue=&truth;
struct IOPCIDevice {}; struct IOAccelConfig;
struct IOFramebuffer:OSObject { uint64_t getRegistryEntryID(){return 42;} };
struct BigSurfDisplayPipe:OSObject {bool bound=true; IOFramebuffer*fb=nullptr; unsigned slot=99; bool bindFramebuffer(IOFramebuffer*f,void*nub,bool,unsigned s){fb=f;slot=s;return bound && nub;}};
static BigSurfDisplayPipe pipes[4]; static int factoryFailAt=-1, bindFailAt=-1; static bool consume=true;
// The family's factory: a new pipe object per call (pipes[index]).
struct IOGraphicsAccelerator2 {OSObject*createDisplayPipe(IOFramebuffer*,unsigned i){pipes[i].bound=bindFailAt!=int(i);return factoryFailAt==int(i)?nullptr:&pipes[i];}};
struct BigSurfAccel:IOGraphicsAccelerator2 {void*getProvider(){return this;} bool fPresentationTrial=true,fPresentationTrace=false,fPresentationReady=false;
 static constexpr unsigned kMaxHeads=4; IOFramebuffer*fFramebuffers[kMaxHeads]={}; unsigned fFramebufferCount=0; OSObject*fPreparedPipes[kMaxHeads]={}; bool ready=false,id=false;
 // The config the family fills before populateAccelConfig (initializeConfigStructure: +0x28 = 1).
 alignas(4) uint8_t config[0x48]={};
 BigSurfAccel(){config[0x28]=1;}
 void populateAccelConfig(IOAccelConfig*); OSObject*createDisplayPipe(IOFramebuffer*,unsigned int);
 bool setProperty(const char*,uint64_t,int){id=true;return false;} bool setProperty(const char*,OSObject*){ready=true;return false;} void removeProperty(const char*k){if(!strcmp(k,"BigSurfPresentationReady"))ready=false;else id=false;} };
// The family's found_framebuffer (0xdffa): refused at config+0x28 framebuffers, else pipe count through the
// accelerator's createDisplayPipe(fb, count), stored unchecked.
struct IOAccelLegacyDisplayMachine { int count=0,stops=0; OSObject*entries[16]={}; BigSurfAccel*fAccel=nullptr; int getFramebufferCount(){return count;}
 void found_framebuffer(IOFramebuffer*fb){uint32_t limit;memcpy(&limit,fAccel->config+0x28,4);if(unsigned(count)>=limit)return;
  if(!consume){entries[count++]=nullptr;return;} entries[count]=fAccel->createDisplayPipe(fb,count);count++;}
 void stop(){stops++;} void free(){} };
struct BigSurfDisplayMachine:IOAccelLegacyDisplayMachine {bool fFamilyStopped=false; bool start(IOPCIDevice*); void stop(); void free();};
// ACTUAL_METHODS
static uint32_t limitOf(BigSurfAccel &a){uint32_t l;memcpy(&l,a.config+0x28,4);return l;}
static void reset(){for(auto &p:pipes){p.refs=1;p.fb=nullptr;} factoryFailAt=bindFailAt=-1;}
static void heads(BigSurfAccel &a,IOFramebuffer *fbs,unsigned n){for(unsigned i=0;i<n;i++)a.fFramebuffers[i]=&fbs[i];a.fFramebufferCount=n;a.populateAccelConfig(reinterpret_cast<IOAccelConfig*>(a.config));}
int main(){
 IOPCIDevice pci; IOFramebuffer fb; BigSurfAccel accel;
 {BigSurfDisplayMachine m;m.fAccel=&accel;accel.fPresentationTrial=false;assert(m.start(&pci));accel.fPresentationTrial=true;assert(!m.start(&pci));}
 // One head as before: config limit left at the family's 1, pipe 0 for framebuffer 0.
 heads(accel,&fb,1); assert(limitOf(accel)==1);
 // Property writes fail here: they are diagnostics, so binding still succeeds.
 {BigSurfDisplayMachine m;m.fAccel=&accel;factoryFailAt=0;assert(!m.start(&pci));factoryFailAt=-1;bindFailAt=0;assert(!m.start(&pci));assert(pipes[0].refs==0);pipes[0].refs=1;bindFailAt=-1;
  assert(m.start(&pci));assert(accel.fPresentationReady && accel.ready && accel.id && fb.refs==1 && m.count==1 && m.entries[0]==&pipes[0] && pipes[0].fb==&fb);assert(m.start(&pci));
  m.stop();assert(m.stops==1 && !accel.ready && !accel.id);m.stop();assert(m.stops==1);accel.fPresentationReady=false;}
 {BigSurfDisplayMachine m;m.fAccel=&accel;consume=false;assert(!m.start(&pci));assert(m.fFamilyStopped && m.stops==1 && !accel.fPresentationReady && !accel.fPreparedPipes[0]);consume=true;assert(!m.start(&pci));m.stop();assert(m.stops==1);}
 // Two and four heads bind in order with pipe indices 0..N-1; the config limit equals the count.
 IOFramebuffer fbs[4];
 for(unsigned n:{2u,4u}){reset(); BigSurfAccel a; heads(a,fbs,n); assert(limitOf(a)==n);
  BigSurfDisplayMachine m;m.fAccel=&a;assert(m.start(&pci));assert(a.fPresentationReady && m.count==int(n) && m.stops==0);
  for(unsigned i=0;i<n;i++){assert(m.entries[i]==&pipes[i] && pipes[i].fb==&fbs[i] && pipes[i].refs==1 && !a.fPreparedPipes[i]);
   assert(pipes[i].slot==i);}}   // #989: a pipe is bound with its index, its head's slot in BigSurfXe's bridge
 // A failing head 2 ends the loop: heads 0 and 1 stay, the unbound pipe is released.
 {reset(); BigSurfAccel a; heads(a,fbs,4); bindFailAt=2; BigSurfDisplayMachine m;m.fAccel=&a;
  assert(m.start(&pci));assert(a.fPresentationReady && m.count==2 && m.stops==0 && pipes[2].refs==0 && !pipes[3].fb);}
 {reset(); BigSurfAccel a; heads(a,fbs,3); factoryFailAt=1; BigSurfDisplayMachine m;m.fAccel=&a;
  assert(m.start(&pci));assert(a.fPresentationReady && m.count==1 && !pipes[2].fb);}
 // A head the family refuses at its limit ends the loop the same way.
 {reset(); BigSurfAccel a; a.fFramebuffers[0]=&fbs[0];a.fFramebuffers[1]=&fbs[1];a.fFramebufferCount=2; BigSurfDisplayMachine m;m.fAccel=&a;
  assert(m.start(&pci));assert(a.fPresentationReady && m.count==1 && pipes[1].refs==0 && !a.fPreparedPipes[1]);}
 // createDisplayPipe hands out pipe i for framebuffer i only.
 {reset(); BigSurfAccel a; heads(a,fbs,2); a.fPreparedPipes[1]=&pipes[1];
  assert(!a.createDisplayPipe(&fbs[0],1) && !a.createDisplayPipe(&fbs[1],2) && a.createDisplayPipe(&fbs[1],1)==&pipes[1] && !a.fPreparedPipes[1]);}
}
