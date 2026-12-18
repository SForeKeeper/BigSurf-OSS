#pragma once
#include <cstdint>
#include <string>
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = -1, kIOReturnUnsupported = -2, kIOReturnNoMemory = -3,
              kIOReturnNoSpace = -4, kIOReturnNotReady = -5, kIOReturnDMAError = -6, kIOReturnError = -7;
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(x)
#define OSDefineMetaClassAndStructors(x, y)
class OSSymbol;
class IOService {
public:
    virtual ~IOService() = default;
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
    bool init(); bool setProperty(const char *, bool); bool attach(IOService *); bool start(IOService *);
    void detach(IOService *); void registerService(); void removeProperty(const char *); void terminate(); void release();
};
class IOPCIDevice : public IOService {};
IOService *testAlloc();
#define OSTypeAlloc(T) static_cast<T *>(testAlloc())
