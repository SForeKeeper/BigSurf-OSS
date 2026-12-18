#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
inline int testAllocFail = 0;   // #676: inject a failed IOMalloc on the pin and lease paths
inline unsigned testAllocations=0;
inline void *testMallocZero(size_t n){++testAllocations;return testAllocFail ? nullptr : calloc(1,n);}
inline void *testMalloc(size_t n){++testAllocations;return testAllocFail ? nullptr : malloc(n);}
#define IOMallocZero(n) testMallocZero(n)
#define IOMalloc(n) testMalloc(n)
#define IOFree(p,n) ::free(p)
#include <cstdio>
inline unsigned testSleeps=0;
#define IOSleep(ms) ((void)(testSleeps+=(ms)))
#define IOLog(...) ((void)std::fprintf(stderr,__VA_ARGS__))
#define BIGSURF_ACCEL_CLAIM_KEY "claim"
using UInt32=uint32_t; using IOReturn=int; constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnUnsupported=2,kIOReturnNotAttached=3,kIOReturnNoMemory=4,kIOReturnVMError=5,kIOReturnNotReady=6,kIOMapReadOnly=1;
void recordEvent(const char *);
#define OSDeclareDefaultStructors(C)
#define OSDefineMetaClassAndStructors(C,B)
class OSSerialize;
class OSObject { public: int refs=1; bool managed=false; const char *label="object"; virtual ~OSObject()=default; virtual bool init(){managed=true;return true;} virtual bool serialize(OSSerialize *) const {return true;} virtual void free() {} void retain(){++refs; recordEvent(label);} virtual void release(){--refs; recordEvent(label);if(!refs&&managed){free();delete this;}} };
class IOService: public OSObject { public: virtual IOReturn callPlatformFunction(const char *,bool,void *,void *,void *,void *) {return 3;} virtual OSObject *getProperty(const char *) {return nullptr;} virtual bool setProperty(const char *,const char *) {return true;}
 virtual bool setProperty(const char *,unsigned long long,unsigned int) {return true;}
 OSObject *markProperty=nullptr; virtual bool setProperty(const char *,OSObject *o) {o->retain(); markProperty=o; return true;} virtual void removeProperty(const char *) {if(markProperty)markProperty->release();markProperty=nullptr;} void free() override {} };
extern OSObject *kOSBooleanTrue;
