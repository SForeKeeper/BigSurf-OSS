#pragma once
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <string>
using UInt32 = uint32_t; using IOReturn = int; using task_t = void *;
constexpr int kIOReturnSuccess=0, kIOReturnBadArgument=-1, kIOReturnUnsupported=-2, kIOReturnNotPrivileged=-3,
 kIOReturnError=-4, kIOReturnOffline=-5, kIOReturnNoDevice=-6, kIOReturnNoMemory=-7, kIOReturnNoResources=-8;
#define OSDeclareDefaultStructors(x)
#define OSDefineMetaClassAndStructors(x,y)
#define OSSafeReleaseNULL(value) do { if (value) { (value)->release(); (value) = nullptr; } } while (0)
// As the kernel's allocator: zeroed, and freed by the last release (an OSObject on the test's stack is not).
#define OSTypeAlloc(T) (allocFail ? nullptr : stubHeap(new T()))
extern bool allocFail, initFail, attachFail, startFail;
struct OSSerialize { uint64_t value = 0; };   // what the last number serialized into it held
class OSObject {
public:
 int objectRefs = 1; bool heap = false; virtual ~OSObject() = default; virtual void free() {}
 virtual void retain() { ++objectRefs; } virtual void release() { if (--objectRefs == 0 && heap) { free(); delete this; } }
 virtual bool serialize(OSSerialize *) const { return false; }
};
template <class T> T *stubHeap(T *object) { object->heap = true; return object; }
class OSDictionary : public OSObject {};
class OSNumber : public OSObject {
public:
 uint64_t number = 0;
 static OSNumber *withNumber(uint64_t value, unsigned) { auto *n = stubHeap(new OSNumber()); n->number = value; return n; }
 bool serialize(OSSerialize *s) const override { s->value = number; return true; }
};
class IOService : public OSObject {
public:
 IOService *provider = nullptr; int refs = 1; bool inactive = false;
 std::map<std::string, OSObject *> properties;   // each retained, released with the service
 ~IOService() override { for (auto &p : properties) p.second->release(); }
 virtual IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
 void free() override {} virtual void stop(IOService *) {} virtual bool start(IOService *) { return !startFail; }
 void release() override { if (--refs == 0) { free(); delete this; } }
 void retain() override { ++refs; } IOService *getProvider() { return provider; }
 bool attach(IOService *p) { if (attachFail) return false; provider=p; return true; }
 void detach(IOService *) { provider=nullptr; }
 bool isInactive() { return inactive; } void terminate() { inactive=true; }
 bool setProperty(const char *, bool) { return true; }
 bool setProperty(const char *key, OSObject *value) {
  value->retain(); OSObject *&slot = properties[key]; if (slot) slot->release(); slot = value; return true;
 }
 OSObject *getProperty(const char *key) { auto p = properties.find(key); return p == properties.end() ? nullptr : p->second; }
};
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
 const uint64_t *scalarInput = nullptr; uint32_t scalarInputCount = 0; const void *structureInput = nullptr;
 uint32_t structureInputSize = 0; void *structureInputDescriptor = nullptr; uint64_t *scalarOutput = nullptr;
 uint32_t scalarOutputCount = 0; void *structureOutput = nullptr; uint32_t structureOutputSize = 0;
 void *structureOutputDescriptor = nullptr; uint32_t structureOutputDescriptorSize = 0;
};
class IOUserClient : public IOService {
public:
 static OSObject *copyClientEntitlement(task_t, const char *);
 virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return !initFail; }
 virtual IOReturn clientClose() { return 0; }
 virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return 0; }
};
