#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using vm_size_t = unsigned long;
constexpr int kIODirectionInOut=1, kIOMemoryKernelUserShared=2, PAGE_SIZE=4096;
constexpr const char *BIGSURF_ACCEL_CLAIM_KEY="claim";
#define BSACCEL_LOG(...) ((void)0)
#define OSDynamicCast(T,p) dynamic_cast<T*>(p)
#define OSSafeReleaseNULL(p) do { if(p){(p)->release();(p)=nullptr;} } while(0)
struct OSObject { int refs=1; virtual ~OSObject()=default; void retain(){refs++;} void release(){refs--;} };
struct OSDictionary: OSObject {}; struct OSNumber: OSObject { uint64_t v=0; uint64_t unsigned64BitValue(){return v;} }; struct OSIterator: OSObject { std::vector<OSObject*> items; size_t i=0; OSObject *getNextObject(){return i<items.size()?items[i++]:nullptr;} };
struct IOService: OSObject { bool claimed=true, inactive=false; IOService *provider=nullptr; OSNumber *index=nullptr; OSObject *getProperty(const char *k){assert(!strcmp(k,"IOFBDependentIndex")); return index;} const char *getName(){return "nub";} IOService *getProvider(){return provider;} bool isInactive(){return inactive;}
 static std::vector<OSObject*> registered; static OSDictionary *serviceMatching(const char *n){assert(!strcmp(n,"IOFramebuffer")); return new OSDictionary;}
 static OSIterator *getMatchingServices(OSDictionary*){auto it=new OSIterator; it->items=registered; return it;} };
std::vector<OSObject*> IOService::registered;
struct IOPCIDevice: IOService {}; struct IOFramebuffer: IOService {};
bool bsaccelClaimed(IOService *p){return p && p->claimed;}
struct IOBufferMemoryDescriptor { char bytes[16384]; static bool fail; static IOBufferMemoryDescriptor *withOptions(int,vm_size_t,int){return fail?nullptr:new IOBufferMemoryDescriptor;} void *getBytesNoCopy(){return bytes;} };
bool IOBufferMemoryDescriptor::fail=false;
struct IOGraphicsAccelerator2 { bool family=true; int stops=0; bool start(IOService*){return family;} void stop(IOService*){stops++;} };
static void *kOSBooleanTrue=(void*)1;
struct BigSurfAccel: IOGraphicsAccelerator2 {
 IOBufferMemoryDescriptor *fStamps=nullptr; std::map<std::string,std::string> properties; std::vector<std::string> events; int fail=0, writes=0; bool registered=false;
 bool setProperty(const char *key, const char *value){events.push_back(key); if(++writes==fail)return false; properties[key]=value; return true;}
 bool setProperty(const char *key, void *){return setProperty(key,"true");}
 void removeProperty(const char *key){events.push_back(std::string("remove:")+key); properties.erase(key);}
 void registerService(){registered=true; events.push_back("register");}
 bool fPresentationTrial=false, fPresentationTrace=false, fPresentationReady=false; static constexpr unsigned kMaxHeads=4; IOFramebuffer *fFramebuffers[kMaxHeads]={}; unsigned fFramebufferCount=0; bool start(IOService*); void stop(IOService*);
};
static bool PE_parse_boot_argn(const char*,void*,unsigned long){return false;}
constexpr vm_size_t kStampBytes=16384;
// ACTUAL_METHODS
int main(){
 IOService p; IOPCIDevice pci, otherPCI; IOService mid; p.provider=&mid; mid.provider=&pci; {BigSurfAccel a; p.claimed=false; assert(!a.start(&p)); assert(!a.fStamps && !a.registered); p.claimed=true;}
 {BigSurfAccel a; IOBufferMemoryDescriptor::fail=true; assert(!a.start(&p)); assert(a.events.empty()); IOBufferMemoryDescriptor::fail=false;}
 {BigSurfAccel a; a.family=false; assert(!a.start(&p)); assert(a.events.empty());}
 for(int i=1;i<=4;i++){BigSurfAccel a; a.fail=i; assert(!a.start(&p)); assert(!a.registered && !a.properties.count("MetalPluginName") && !a.properties.count("MetalPluginClassName") && !a.properties.count("IOGLBundleName")); assert(a.stops==1);}
 {BigSurfAccel a; assert(a.start(&p)); assert(a.events[1]=="MetalPluginClassName" && a.events[2]=="MetalPluginName" && a.events[3]=="IOGLBundleName" && a.events[4]=="register"); assert(a.properties["IOGLBundleName"]=="AppleMetalOpenGLRenderer"); a.stop(&p); assert(!a.properties.count("MetalPluginName") && !a.properties.count("MetalPluginClassName") && !a.properties.count("IOGLBundleName") && a.stops==1);}
 // One active framebuffer under the same PCI device is retained; absent or ambiguous leaves none.
 IOFramebuffer fb, fb2, other, gone; fb.provider=fb2.provider=gone.provider=&pci; other.provider=&otherPCI; gone.inactive=true;
 {BigSurfAccel a; IOService::registered={&other}; assert(a.start(&p) && !a.fFramebufferCount);}
 {BigSurfAccel a; IOService::registered={&fb,&fb2}; assert(a.start(&p) && !a.fFramebufferCount && !a.fFramebuffers[0] && fb.refs==1 && fb2.refs==1);}
 {BigSurfAccel a; IOService::registered={&other,&gone,&fb}; assert(a.start(&p) && a.fFramebufferCount==1 && a.fFramebuffers[0]==&fb && fb.refs==2);
  a.fPresentationReady=true; a.stop(&p); assert(!a.fPresentationReady && a.fFramebuffers[0]==&fb); fb.refs=1;}
 // Heads: ordered by IOFBDependentIndex (absent = 0), dense from 0, at most four; a gap ends the list,
 // a duplicate index leaves none.
 OSNumber n[6]; for(int i=0;i<6;i++) n[i].v=i; IOFramebuffer h[6]; for(int i=0;i<6;i++){h[i].provider=&pci; h[i].index=&n[i];}
 {BigSurfAccel a; IOService::registered={&h[1],&other,&h[3],&fb,&h[2]}; assert(a.start(&p) && a.fFramebufferCount==4);
  assert(a.fFramebuffers[0]==&fb && a.fFramebuffers[1]==&h[1] && a.fFramebuffers[2]==&h[2] && a.fFramebuffers[3]==&h[3]);
  assert(fb.refs==2 && h[1].refs==2 && h[2].refs==2 && h[3].refs==2); fb.refs=h[1].refs=h[2].refs=h[3].refs=1;}
 {BigSurfAccel a; IOService::registered={&h[0],&h[1],&h[3],&h[4],&h[5]}; assert(a.start(&p) && a.fFramebufferCount==2 && a.fFramebuffers[1]==&h[1] && !a.fFramebuffers[2]);
  assert(h[3].refs==1 && h[4].refs==1); h[0].refs=h[1].refs=1;}
 {BigSurfAccel a; IOService::registered={&h[1],&h[2]}; assert(a.start(&p) && !a.fFramebufferCount && h[1].refs==1);}
 {BigSurfAccel a; IOService::registered={&h[0],&h[1],&fb}; assert(a.start(&p) && !a.fFramebufferCount && h[0].refs==1 && h[1].refs==1 && fb.refs==1);}
}
