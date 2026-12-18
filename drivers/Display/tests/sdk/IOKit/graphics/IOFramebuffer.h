// SPDX-License-Identifier: MIT
// Host-only stand-in for the kernel IOKit classes BigSurfFramebuffer.cpp uses,
// selected with -I drivers/Display/tests/sdk by tests/FramebufferTests.cpp.
// Graphics types and constants come from the macOS SDK's own
// IOKit/graphics/IOGraphicsTypes.h. The class layouts are padded to the 25G241
// sizes and member offsets that BigSurfFramebuffer.cpp asserts. Registry
// entries keep their properties and service-plane children; the global
// registry walk (kIORegistryIterateRecursively) returns mockRegistry().
#pragma once
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <functional>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, super)
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSTypeAlloc(type) new type

enum { kIOMemoryMapperNone = 0x800 };
inline void IOLog(const char *, ...) {}
// Boot arguments the test sets; only int values are used.
inline unsigned &mockBaseGammaCalls() { static unsigned calls = 0; return calls; }   // IOFramebuffer::setGammaTable
inline std::map<std::string, int> &mockBootArgs() { static std::map<std::string, int> args; return args; }
inline bool PE_parse_boot_argn(const char *name, void *value, int size) {
    auto found = mockBootArgs().find(name);
    if (found == mockBootArgs().end() || size != sizeof(int)) return false;
    memcpy(value, &found->second, sizeof(int));
    return true;
}

struct PE_Video {
    unsigned long v_baseAddr, v_rowBytes, v_width, v_height, v_depth, v_display;
    char v_pixelFormat[64];
    unsigned long v_offset, v_length;
    unsigned char v_rotate, v_scale;
    char reserved1[2];
    long reserved2;
};

class OSMetaClass {
public:
    explicit OSMetaClass(const char *name) : name_(name) {}
    const char *getClassName() const { return name_; }
private:
    const char *name_;
};
class OSObject {
public:
    virtual ~OSObject() = default;
    virtual const OSMetaClass *getMetaClass() const { static OSMetaClass meta("OSObject"); return &meta; }
    void retain() const { ++retainCount; }
    void release() const { if (!--retainCount) delete this; }
    mutable int retainCount = 1;
};
static OSObject *const kOSBooleanTrue = new OSObject;
static OSObject *const kOSBooleanFalse = new OSObject;
using IOFBInterruptProc = void (*)(OSObject *, void *);
class OSString : public OSObject {
public:
    explicit OSString(const char *s) : value(s) {}
    static OSString *withCString(const char *s) { return new OSString(s); }
    const char *getCStringNoCopy() const { return value.c_str(); }
    std::string value;
};
class OSSymbol : public OSObject {
public: explicit OSSymbol(const char *s) : value(s ? s : "") {} bool isEqualTo(const char *s) const {return s && value==s;} const char *getCStringNoCopy() const { return value.c_str(); } std::string value;
};
class OSNumber : public OSObject {
public:
    explicit OSNumber(unsigned long long v, unsigned width=0) : value(v), bits(width) {}
    static OSNumber *withNumber(unsigned long long v, unsigned width) { return new OSNumber(v, width); }
    unsigned long long unsigned64BitValue() const { return value; }
    uint32_t unsigned32BitValue() const { return uint32_t(value); }
    unsigned long long value; unsigned bits;
};
class OSData : public OSObject {
public:
    OSData(const void *b, unsigned n) : bytes(static_cast<const uint8_t *>(b), static_cast<const uint8_t *>(b) + n) {}
    static OSData *withBytes(const void *b, unsigned n) { return new OSData(b, n); }
    unsigned getLength() const { return unsigned(bytes.size()); }
    const void *getBytesNoCopy() const { return bytes.empty() ? nullptr : bytes.data(); }
    std::vector<uint8_t> bytes;
};
class OSArray : public OSObject {
public:
    ~OSArray() override { for (auto o : items) o->release(); }
    void add(OSObject *o) { items.push_back(o); }
    static OSArray *withCapacity(unsigned) { return new OSArray; }
    bool setObject(OSObject *o) { o->retain(); items.push_back(o); return true; }
    unsigned getCount() const { return unsigned(items.size()); }
    OSObject *getObject(unsigned i) const { return i < items.size() ? items[i] : nullptr; }
    std::vector<OSObject *> items; // owned
};
class IORegistryPlane;
static const IORegistryPlane *const gIOServicePlane = nullptr;
enum { kIORegistryIterateRecursively = 1 };
class IORegistryEntry : public OSObject {
public:
    ~IORegistryEntry() override { for (auto &p : properties) p.second->release(); }
    virtual const char *getName(const IORegistryPlane * = nullptr) const { return name.c_str(); }
    void setName(const char *n, const IORegistryPlane * = nullptr) { name = n; }
    bool setProperty(const char *key, OSObject *value) {
        value->retain();
        auto &slot = properties[key];
        if (slot) slot->release();
        slot = value;
        return true;
    }
    bool setProperty(const char *key, const char *value) { return put(key, new OSString(value)); }
    bool setProperty(const char *key, bool value) { return put(key, new OSNumber(value)); }
    bool setProperty(const char *key, unsigned long long value, unsigned bits) { return put(key, new OSNumber(value,bits)); }
    OSObject *getProperty(const char *key) const { auto found=properties.find(key); return found==properties.end()?nullptr:found->second; }
    void removeProperty(const char *key) { auto found=properties.find(key); if(found!=properties.end()){found->second->release();properties.erase(found);} }
    OSObject *copyProperty(const char *key) const {
        auto found = properties.find(key);
        if (found == properties.end()) return nullptr;
        found->second->retain();
        return found->second;
    }
    std::string string(const char *key) const {
        auto found = properties.find(key);
        auto s = found == properties.end() ? nullptr : dynamic_cast<OSString *>(found->second);
        return s ? s->value : std::string("<absent>");
    }
    unsigned long long number(const char *key) const {
        auto found = properties.find(key);
        auto n = found == properties.end() ? nullptr : dynamic_cast<OSNumber *>(found->second);
        return n ? n->value : ~0ULL;
    }
    static IORegistryEntry *getRegistryRoot() { static IORegistryEntry root; return &root; }
    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane * = nullptr);
    std::string name;
    std::vector<IORegistryEntry *> children;
    std::map<std::string, OSObject *> properties;
private:
    bool put(const char *key, OSObject *value) { setProperty(key, value); value->release(); return true; }
};
// /options (IODTNVRAM) as fromPath finds it; null: a machine without NVRAM.
inline IORegistryEntry *&mockOptions() { static IORegistryEntry *options = nullptr; return options; }
inline IORegistryEntry *IORegistryEntry::fromPath(const char *path, const IORegistryPlane *) {
    IORegistryEntry *entry = path && !strcmp(path, "/options") ? mockOptions() : nullptr;
    if (entry) entry->retain();
    return entry;
}
// Every recursive walk returns these entries, whatever the root.
inline std::vector<IORegistryEntry *> &mockRegistry() { static std::vector<IORegistryEntry *> entries; return entries; }
class IORegistryIterator : public OSObject {
public:
    static IORegistryIterator *iterateOver(IORegistryEntry *root, const IORegistryPlane *, IOOptionBits options = 0) {
        auto iterator = new IORegistryIterator;
        iterator->entries = (options & kIORegistryIterateRecursively) ? mockRegistry() : root->children;
        return iterator;
    }
    IORegistryEntry *getNextObject() { return next < entries.size() ? entries[next++] : nullptr; }
private:
    std::vector<IORegistryEntry *> entries;
    size_t next = 0;
};

class IOMemoryMap;
inline int &mockMapFault() { static int fault=0; return fault; }
inline std::function<void()> &mockMapAddressHook() { static std::function<void()> hook; return hook; }
class IOMemoryDescriptor : public OSObject {
public:
    IOMemoryDescriptor(uint64_t p = 0, uint64_t l = 0, IOOptionBits t = 0) : physical(p), length(l), tag(t) {}
    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *run, IOOptionBits) {
        if (run) *run = offset < length ? length - offset : 0;
        return offset < length ? physical + offset : 0;
    }
    IOByteCount getLength() const { return length; }
    IOMemoryMap *map(IOOptionBits);
    uint64_t physical, length;
    IOOptionBits tag;
};
class IODeviceMemory : public IOMemoryDescriptor {
public:
    using IOMemoryDescriptor::IOMemoryDescriptor;
};

class IOPlatformExpert;
inline std::function<void(void *, int)> &mockBusyNotifier() { static std::function<void(void *, int)> f; return f; }
inline std::function<void(void *, UInt32)> &mockMessageClients() { static std::function<void(void *, UInt32)> f; return f; }
inline std::function<void()> &mockSuperStop() { static std::function<void()> f; return f; }
inline bool &mockSuperStartFailure() { static bool fail=false; return fail; }
inline std::map<const void *, int> &mockBusy() { static std::map<const void *, int> busy; return busy; }
// #119 power management: the kernel IOPM types, and one journal of every PM
// call, framebuffer event and base power attribute in the order they happen
// (tests append the bridge's power ops to it).
typedef unsigned long IOPMPowerFlags;
enum { kIOPMPowerStateVersion1 = 1 };
enum { kIOPMPowerOn = 0x2, kIOPMDeviceUsable = 0x8000, kIOPMPreventSystemSleep = 0x0010,
       IOPMPowerOn = kIOPMPowerOn, IOPMDeviceUsable = kIOPMDeviceUsable };
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime,
        powerDomainBudget;
};
inline std::vector<std::string> &mockPowerJournal() { static std::vector<std::string> j; return j; }
enum { kIOServiceSynchronous = 0x00000002 };
class IOService : public IORegistryEntry {
public:
    // PM as the framebuffer uses it (state kept beside the object: the layout is
    // padded to the release sizes). getPowerState is the state PM last reached.
    struct Pm { std::vector<IOPMPowerState> states; unsigned long current = 0; };
    static std::map<const IOService *, Pm> &pmAll() { static std::map<const IOService *, Pm> all; return all; }
    Pm &pm() { return pmAll()[this]; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *states, unsigned long count) {
        pm().states.assign(states, states + count);
        mockPowerJournal().push_back("register " + std::to_string(count));
        return kIOReturnSuccess;
    }
    IOReturn temporaryPowerClampOn() { mockPowerJournal().push_back("clamp"); return kIOReturnSuccess; }
    IOReturn changePowerStateTo(unsigned long state) {
        mockPowerJournal().push_back("request " + std::to_string(state));
        return kIOReturnSuccess;
    }
    unsigned long getPowerState() { return pm().current; }
    virtual unsigned long maxCapabilityForDomainState(IOPMPowerFlags) { return 0; }
    virtual unsigned long initialPowerStateForDomainState(IOPMPowerFlags) { return 0; }
    virtual unsigned long powerStateForDomainState(IOPMPowerFlags) { return 0; }
    ~IOService() override { for (auto m : deviceMemory) m->release(); pmAll().erase(this); }
    virtual IOService *probe(IOService *, SInt32 *) { return this; }
    virtual bool start(IOService *) { return !mockSuperStartFailure(); }
    virtual void stop(IOService *) { if (mockSuperStop()) mockSuperStop()(); }
    virtual void free() {}
    virtual bool open(IOService *) { ++opens; return true; }
    // Service-plane attach and terminate as IOKit does them for a service a
    // driver creates itself (#107 B2 heads): terminate stops and detaches.
    virtual bool init() { return true; }
    bool attach(IOService *p) { provider = p; p->children.push_back(this); retain(); return true; }
    void detach(IOService *p) {
        for (auto i = p->children.begin(); i != p->children.end(); ++i) if (*i == this) { p->children.erase(i); break; }
        if (provider == p) { provider = nullptr; release(); }
    }
    bool terminate(unsigned = 0) { if (IOService *p = provider) { retain(); stop(p); detach(p); release(); } return true; }
    IOService *getProvider() const { return provider; }
    uint64_t getRegistryEntryID() const { return uint64_t(reinterpret_cast<uintptr_t>(this)); }
    IOService *provider = nullptr;
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
    virtual IOReturn callPlatformFunction(const char *name, bool wait, void *a, void *b, void *c, void *d) { OSSymbol symbol(name); return callPlatformFunction(&symbol,wait,a,b,c,d); }
    void adjustBusy(int delta) { mockBusy()[this] += delta; if (mockBusyNotifier()) mockBusyNotifier()(this, delta); }
    // Registered services (beside the object: the layout is the 25G241 ABI).
    static std::set<const IOService *> &mockRegistered() { static std::set<const IOService *> all; return all; }
    void registerService(unsigned = 0) { mockRegistered().insert(this); }
    void messageClients(UInt32 type) { if (mockMessageClients()) mockMessageClients()(this, type); }
    static IOPlatformExpert *getPlatform();
    unsigned getDeviceMemoryCount() { return unsigned(deviceMemory.size()); }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned i) { return i < deviceMemory.size() ? deviceMemory[i] : nullptr; }
    std::vector<IODeviceMemory *> deviceMemory; // owned references
    int opens = 0;
};
class IOPlatformExpert : public IOService {
public:
    PE_Video video{};
    virtual IOReturn getConsoleInfo(PE_Video *out) { *out = video; return kIOReturnSuccess; }
};
inline IOPlatformExpert *IOService::getPlatform() { static IOPlatformExpert platform; return &platform; }
enum {
    kIOPCIConfigBaseAddress0 = 0x10, kIOPCIConfigBaseAddress1 = 0x14, kIOPCIConfigBaseAddress2 = 0x18,
    kIOPCIConfigBaseAddress3 = 0x1c, kIOPCIConfigBaseAddress4 = 0x20, kIOPCIConfigBaseAddress5 = 0x24
};
class IOPCIDevice : public IOService {
public:
    // As IOPCIDevice: the first range whose tag is the BAR register.
    virtual IODeviceMemory *getDeviceMemoryWithRegister(UInt8 reg) {
        for (auto m : deviceMemory) if (m->tag == reg) return m;
        return nullptr;
    }
};

class IOMemoryMap : public OSObject {
public:
    explicit IOMemoryMap(IOMemoryDescriptor *d, IOOptionBits opts) : descriptor(d), options(opts), bytes(d->length) { if (posix_memalign(&base,4096,bytes)) base=nullptr; if(base) memset(base,0xa5,bytes); }
    ~IOMemoryMap() override { std::free(base); }
    IOMemoryDescriptor *getMemoryDescriptor() { return descriptor; }
    IOByteCount getLength() {return bytes;}
    uintptr_t getVirtualAddress() {if(mockMapAddressHook())mockMapAddressHook()();return reinterpret_cast<uintptr_t>(base);}
    IOOptionBits getMapOptions() {return options;}
    IOMemoryDescriptor *descriptor; IOOptionBits options; size_t bytes; void *base=nullptr;
};
inline IOMemoryMap *IOMemoryDescriptor::map(IOOptionBits opts) {return mockMapFault()==1 ? nullptr : new IOMemoryMap(this,opts);}


class IOGraphicsDevice : public IOService {
protected:
    char layout0_[0x88 - sizeof(IOService)];
};
class IOFramebuffer;
using IOFramebufferNotificationHandler = IOReturn (*)(OSObject *, void *, IOFramebuffer *, IOIndex, void *);
// IONotifier as IOFramebuffer::addFramebufferNotification returns it: remove() unregisters and releases.
class IONotifier : public OSObject {
public:
    IOFramebufferNotificationHandler handler = nullptr; OSObject *target = nullptr; void *ref = nullptr;
    bool removed = false;
    virtual void remove() { removed = true; handler = nullptr; release(); }
};
inline std::map<const void *, std::vector<IONotifier *>> &mockNotifiers() { static std::map<const void *, std::vector<IONotifier *>> n; return n; }
// convertCursorImage boundary: test supplies its native straight-alpha ARGB output. The
// production uploader performs Intel's premultiplication and padded-square packing itself.
struct MockCursorImage {
    uint32_t width = 2, height = 2;
    uint16_t hotspotX = 4, hotspotY = 5;
    bool supported = true;
    std::vector<uint32_t> pixels{0xff123456, 0x80804020, 0x00ffffff, 0x0100ff00};
};
inline unsigned &mockCursorConversions() { static unsigned n = 0; return n; }
class IOFramebuffer : public IOGraphicsDevice {
protected:
    char layout1_[0x140 - 0x88];
    volatile unsigned char *fFrameBuffer = nullptr;
    char layout2_[0x158 - 0x148];
    IOMemoryMap *fVramMap = nullptr;
    IOByteCount fVramMapOffset = 0;
    char layout3_[0x1d0 - 0x168];
public:
    virtual IOReturn registerForInterruptType(IOSelect, IOFBInterruptProc, OSObject *, void *, void **) {return kIOReturnUnsupported;}
    virtual IOReturn unregisterInterrupt(void *) {return kIOReturnUnsupported;}
    virtual IOReturn setInterruptState(void *, UInt32) {return kIOReturnUnsupported;}
    virtual IOReturn enableController() { return kIOReturnSuccess; }
    virtual bool isConsoleDevice() { return false; }
    virtual IODeviceMemory *getApertureRange(IOPixelAperture) { return nullptr; }
    virtual IODeviceMemory *getVRAMRange() { return nullptr; }
    virtual const char *getPixelFormats() { return nullptr; }
    virtual IOItemCount getDisplayModeCount() { return 0; }
    virtual IOReturn getDisplayModes(IODisplayModeID *) { return kIOReturnUnsupported; }
    virtual IOReturn getInformationForDisplayMode(IODisplayModeID, IODisplayModeInformation *) { return kIOReturnUnsupported; }
    virtual UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) { return 0; }
    virtual IOReturn getPixelInformation(IODisplayModeID, IOIndex, IOPixelAperture, IOPixelInformation *) { return kIOReturnUnsupported; }
    virtual IOReturn getCurrentDisplayMode(IODisplayModeID *, IOIndex *) { return kIOReturnUnsupported; }
    virtual IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) { return kIOReturnUnsupported; }
    virtual IOReturn getStartupDisplayMode(IODisplayModeID *, IOIndex *) { return kIOReturnUnsupported; }
    virtual IOReturn setDisplayMode(IODisplayModeID, IOIndex) { return kIOReturnUnsupported; }
    virtual IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *) { return kIOReturnUnsupported; }
    // IOGraphics 25G241: both bases return 0xe00002c7 (0x20022, 0x2002e).
    virtual IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) { ++mockBaseGammaCalls(); return kIOReturnUnsupported; }
    virtual IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) { ++mockBaseGammaCalls(); return kIOReturnUnsupported; }
    virtual bool convertCursorImage(void *opaque, IOHardwareCursorDescriptor *description, IOHardwareCursorInfo *info) {
        ++mockCursorConversions();
        auto *image = static_cast<MockCursorImage *>(opaque);
        if (!image || !image->supported || image->width > description->width || image->height > description->height)
            return false;
        if (description->bitDepth != 32 || description->numColors || description->supportedSpecialEncodings) return false;
        info->cursorWidth = image->width; info->cursorHeight = image->height;
        info->cursorHotSpotX = image->hotspotX; info->cursorHotSpotY = image->hotspotY;
        if (image->pixels.size() < size_t(image->width) * image->height) return false;
        memcpy(info->hardwareCursorData, image->pixels.data(), size_t(image->width) * image->height * 4);
        return true;
    }
    virtual IOReturn setCursorImage(void *) { return kIOReturnUnsupported; }
    virtual IOReturn setCursorState(SInt32, SInt32, bool) { return kIOReturnUnsupported; }
    virtual IOReturn getAttribute(IOSelect, uintptr_t *) { return kIOReturnUnsupported; }
    // As IOFramebuffer::setAttribute (G/IOFramebuffer.cpp:11774-11789): 'pwrs'
    // becomes the virtual 'powr'; a 'powr' that reaches the base starts the mux path.
    virtual IOReturn setAttribute(IOSelect attribute, uintptr_t value) {
        if (attribute == kIOPowerStateAttribute) return setAttribute(kIOPowerAttribute, value);
        if (attribute == kIOPowerAttribute) { mockPowerJournal().push_back("mux " + std::to_string(value)); return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn handleEvent(IOIndex event, void * = nullptr) {
        mockPowerJournal().push_back("event " + std::to_string(event));
        return kIOReturnSuccess;
    }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long state, IOService *) {
        mockPowerJournal().push_back("will " + std::to_string(state));
        return kIOReturnSuccess;
    }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long state, IOService *) {
        pm().current = state;
        mockPowerJournal().push_back("did " + std::to_string(state));
        return kIOReturnSuccess;
    }
    // checkPowerWork's call (G/IOFramebuffer.cpp:7418) for a PM change to state.
    void familyPower(unsigned long state) {
        powerStateWillChangeTo(0, state, this);
        setAttribute(kIOPowerStateAttribute, state);
        powerStateDidChangeTo(0, state, this);
    }
    virtual IOItemCount getConnectionCount() { return 1; }
    virtual IOReturn getAttributeForConnection(IOIndex, IOSelect, uintptr_t *) { return kIOReturnUnsupported; }
    virtual IOReturn getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *) { return kIOReturnUnsupported; }
    virtual IOReturn setAttributeForConnection(IOIndex, IOSelect, uintptr_t) { return kIOReturnUnsupported; }
    virtual IOReturn getTimingInfoForDisplayMode(IODisplayModeID, IOTimingInformation *) { return kIOReturnUnsupported; }
    virtual IOReturn validateDetailedTiming(void *, IOByteCount) { return kIOReturnUnsupported; }
    virtual IOReturn setDetailedTimings(OSArray *) { return kIOReturnUnsupported; }
    // IOFramebuffer::addFramebufferNotification (G/IOFramebuffer.cpp:12193); deliverFramebufferNotification
    // calls each live handler (G:7026 delivers kIOFBNotifyClamshellChange under the controller gate).
    // (Kept outside the object: the class size is the 25G241 ABI.)
    IONotifier *addFramebufferNotification(IOFramebufferNotificationHandler h, OSObject *t, void *r) {
        auto n = new IONotifier; n->handler = h; n->target = t; n->ref = r; n->retain(); mockNotifiers()[this].push_back(n); return n;
    }
    IOReturn deliverFramebufferNotification(IOIndex event, void *info = nullptr) {
        for (IONotifier *n : mockNotifiers()[this]) if (n->handler) n->handler(n->target, n->ref, this, event, info);
        return kIOReturnSuccess;
    }
    ~IOFramebuffer() override { for (IONotifier *n : mockNotifiers()[this]) n->release(); mockNotifiers().erase(this); }
    virtual bool hasDDCConnect(IOIndex) { return false; }
    virtual IOReturn getDDCBlock(IOIndex, UInt32, IOSelect, IOOptionBits, UInt8 *, IOByteCount *) { return kIOReturnUnsupported; }
};
enum { kIODDCBlockTypeEDID = 0 };
enum { kIOFBNotifyDidPowerOff = 5, kIOFBNotifyWillPowerOn = 6, kIOFBNotifyWillPowerOff = 7, kIOFBNotifyDidPowerOn = 8, kIOFBNotifyClamshellChange = 20 };
