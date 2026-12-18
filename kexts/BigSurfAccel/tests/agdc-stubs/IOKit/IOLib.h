#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnUnsupported=2,kIOReturnNotReady=3;
#define OSDynamicCast(T,o) dynamic_cast<T *>(o)
#define OSSafeReleaseNULL(o) do {if(o){(o)->release();(o)=nullptr;}} while(0)
class OSObject {public: virtual ~OSObject()=default;int refs=1;virtual void retain(){++refs;}virtual void release(){--refs;}};
class OSNumber:public OSObject {public:uint64_t value;explicit OSNumber(uint64_t v):value(v){}uint64_t unsigned64BitValue() const{return value;}};
class OSArray:public OSObject {public:OSObject *items[16]={};unsigned count=0;unsigned getCount() const{return count;}OSObject *getObject(unsigned i) const{return i<count?items[i]:nullptr;}};
struct IORegistryPlane; extern const IORegistryPlane *gIOServicePlane; constexpr unsigned kIORegistryIterateRecursively=1;
class IOService:public OSObject {public:IOService *provider=nullptr;uint64_t id=0;int report=0;
 // A recursive registry search below this entry finds panel when set (DisplayEarly's property).
 OSObject *panel=nullptr;int searches=0;
 OSObject *copyProperty(const char *key,const IORegistryPlane *plane,unsigned options){++searches;
  if(plane!=gIOServicePlane||options!=kIORegistryIterateRecursively||std::strcmp(key,"BigSurfPanelTiming")||!panel) return nullptr;panel->retain();return panel;}
 // The entry's own property (a head framebuffer's current mode).
 OSObject *own=nullptr;OSObject *copyProperty(const char *key){if(std::strcmp(key,"BigSurfPanelTiming")||!own) return nullptr;own->retain();return own;}
 virtual IOService *getProvider(){return provider;}virtual bool start(IOService *){return true;}virtual void stop(IOService *){}virtual void free(){}
 // #128 X5b/X6b: the framebuffer's "BigSurfScanoutL10r" and the AGDC format word published back.
 OSObject *l10r=nullptr,*postGamma=nullptr;uint64_t planeFormats=0,postGammaRefresh=0;OSObject *getProperty(const char *key){
  return !std::strcmp(key,"BigSurfScanoutL10r")?l10r:!std::strcmp(key,"BigSurfPostGamma")?postGamma:nullptr;}
 uint64_t getRegistryEntryID(){return id;}bool setProperty(const char *key,uint64_t v,unsigned){++report;if(!std::strcmp(key,"BigSurfAGDCPlaneFormats"))planeFormats=v;
  if(!std::strcmp(key,"BigSurfAGDCPostGamma"))postGammaRefresh=v;return true;}bool setProperty(const char *,bool){++report;return true;}
 char text[1600]={};bool setProperty(const char *,const char *v){++report;std::strncpy(text,v,sizeof text-1);return true;}
 // #128 X6c: the framebuffer selector; the request is copied, the answer is platformResult.
 int platformCalls=0;char platformName[64]={};unsigned char platformArg[64]={};int platformResult=0;
 int callPlatformFunction(const char *name,bool,void *a,void *,void *,void *){++platformCalls;std::strncpy(platformName,name,sizeof platformName-1);
  std::memcpy(platformArg,a,40);return platformResult;}};
// #128: the probe's allocation, lock and switch.
#include <cstdio>
#include <cstdlib>
#define IOMallocZero(n) calloc(1,n)
#define IOFree(p,n) ::free(p)
struct IOLock {int held=0;};
inline IOLock *IOLockAlloc(){return new IOLock;} inline void IOLockFree(IOLock *l){delete l;}
inline void IOLockLock(IOLock *l){++l->held;} inline void IOLockUnlock(IOLock *l){--l->held;}
inline unsigned testHdrArg=0,testEdrSdpArg=0,testGammaArg=0;
inline bool PE_parse_boot_argn(const char *name,void *value,int size){
 const unsigned *v=!std::strcmp(name,"bigsurf-hdr-test")?&testHdrArg:!std::strcmp(name,"bigsurf-edr-sdp")?&testEdrSdpArg:
  !std::strcmp(name,"bigsurf-gamma")?&testGammaArg:nullptr;
 if(!v||!*v||size!=sizeof *v) return false;std::memcpy(value,v,sizeof *v);return true;}
class IOPCIDevice:public IOService {};
extern OSObject *kOSBooleanTrue;
struct IOExternalMethodArguments {};
