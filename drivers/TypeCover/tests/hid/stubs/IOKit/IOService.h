// SPDX-License-Identifier: GPL-2.0-or-later
// Host IOKit and IOHIDDevice double for TypeCoverHID work-loop isolation tests.
//
// Models XNU's provider-inherited IOService::getWorkLoop(), recursive IOWorkLoop
// gate and worker thread, IOCommandGate, IOInterruptEventSource, and IOHIDFamily
// 25G241's gate contracts: IOHIDDevice::start binds its report gate to
// getWorkLoop(), IOHIDDevice::handleReport closes that gate around each input
// report, and IOHIDLibUserClient::externalMethod holds a command gate on the
// same work loop across synchronous getReport and setReport calls.
#ifndef TYPECOVER_TEST_IOKIT_IOSERVICE_H
#define TYPECOVER_TEST_IOKIT_IOSERVICE_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <strings.h>
#include <thread>
#include <vector>

using UInt8 = uint8_t;
using UInt16 = uint16_t;
using UInt32 = uint32_t;
using UInt64 = uint64_t;
using SInt8 = int8_t;
using SInt16 = int16_t;
using SInt32 = int32_t;
using SInt64 = int64_t;
using IOOptionBits = uint32_t;
using IOReturn = int32_t;
using AbsoluteTime = uint64_t;
using task_t = void*;

#ifndef PACKED
#define PACKED __attribute__((packed))
#endif
#ifndef EXPORT
#define EXPORT __attribute__((visibility("default")))
#endif
#ifndef LOG
#define LOG(fmt, ...) do { if (false) (void)sizeof(fmt); } while (0)
#endif

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnNoResources = static_cast<IOReturn>(0xe00002be);
constexpr IOReturn kIOReturnNoDevice = static_cast<IOReturn>(0xe00002c0);
constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnNoSpace = static_cast<IOReturn>(0xe00002d5);
constexpr IOReturn kIOReturnTimeout = static_cast<IOReturn>(0xe00002d6);
constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8);
constexpr IOReturn kIOReturnUnderrun = static_cast<IOReturn>(0xe00002e7);
constexpr IOReturn kIOReturnNotFound = static_cast<IOReturn>(0xe00002f0);

constexpr UInt8 kIOUSBDecriptorTypeHID = 0x21;
constexpr UInt8 kIOUSBDecriptorTypeReport = 0x22;

enum IOHIDReportType : uint32_t {
    kIOHIDReportTypeInput = 0,
    kIOHIDReportTypeOutput = 1,
    kIOHIDReportTypeFeature = 2,
};

enum IODirection : uint32_t {
    kIODirectionNone = 0,
    kIODirectionIn = 1,
    kIODirectionOut = 2,
    kIODirectionInOut = 3,
};

#define iokit_vendor_specific_msg(msg) (static_cast<UInt32>(0xe0004000u | ((msg) & 0x3fffu)))

constexpr const char* kIOClientPrivilegeAdministrator = "root";
constexpr const void* gIOServicePlane = nullptr;
constexpr IOOptionBits kIORegistryIterateRecursively = 1;

inline task_t current_task() { return nullptr; }

inline void clock_get_uptime(UInt64* now) {
    *now = static_cast<UInt64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void absolutetime_to_nanoseconds(UInt64 abs, UInt64* ns) { *ns = abs; }

struct IOLock { std::mutex mutex; };
inline IOLock* IOLockAlloc() { return new IOLock(); }
inline void IOLockFree(IOLock* lock) { delete lock; }
inline void IOLockLock(IOLock* lock) { lock->mutex.lock(); }
inline void IOLockUnlock(IOLock* lock) { lock->mutex.unlock(); }

class OSObject {
public:
    explicit OSObject(bool immortal = false) : immortal_(immortal) {
        if (!immortal_) ++liveObjects();
    }
    virtual ~OSObject() {
        if (!immortal_) --liveObjects();
    }
    virtual bool init() { return true; }
    void retain() const {
        if (!immortal_) ref_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void release() const {
        if (immortal_) return;
        if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            const_cast<OSObject*>(this)->free();
    }
    virtual void free() { delete this; }
    int getRetainCount() const { return ref_count_.load(std::memory_order_acquire); }

    static std::atomic<int>& liveObjects() {
        static std::atomic<int> count {0};
        return count;
    }

private:
    bool immortal_ {false};
    mutable std::atomic<int> ref_count_ {1};
};

#define OSDeclareDefaultStructors(cls) \
public: \
    cls() = default; \
    ~cls() override = default;

#define OSDefineMetaClassAndStructors(cls, super_cls)
#define OSTypeAlloc(cls) (new cls())
#define OSDynamicCast(cls, obj) (dynamic_cast<cls*>(obj))
#define OSSafeReleaseNULL(ptr) do { if (ptr) { (ptr)->release(); (ptr) = nullptr; } } while (0)

template <typename TargetFn, typename MethodPtr, MethodPtr Method>
struct TypeCoverMemberTrampoline;

template <typename R, typename T, R (T::*Method)()>
struct TypeCoverMemberTrampoline<R (*)(OSObject*, void*, void*, void*, void*), R (T::*)(), Method> {
    static R call(OSObject* owner, void*, void*, void*, void*) {
        return (static_cast<T*>(owner)->*Method)();
    }
};

template <typename T, typename A0, void (T::*Method)(A0)>
struct TypeCoverMemberTrampoline<void (*)(OSObject*, A0), void (T::*)(A0), Method> {
    static void call(OSObject* owner, A0 a0) {
        (static_cast<T*>(owner)->*Method)(a0);
    }
};

template <typename T, typename A0, typename A1, void (T::*Method)(A0, A1)>
struct TypeCoverMemberTrampoline<void (*)(OSObject*, A0, A1), void (T::*)(A0, A1), Method> {
    static void call(OSObject* owner, A0 a0, A1 a1) {
        (static_cast<T*>(owner)->*Method)(a0, a1);
    }
};

template <typename T, typename A0, typename A1, typename A2, typename A3, void (T::*Method)(A0, A1, A2, A3)>
struct TypeCoverMemberTrampoline<void (*)(OSObject*, A0, A1, A2, A3), void (T::*)(A0, A1, A2, A3), Method> {
    static void call(OSObject* owner, A0 a0, A1 a1, A2 a2, A3 a3) {
        (static_cast<T*>(owner)->*Method)(a0, a1, a2, a3);
    }
};

#define OSMemberFunctionCast(type, self, func) \
    ((void)(self), &TypeCoverMemberTrampoline<type, decltype(func), (func)>::call)

class OSBoolean : public OSObject {
public:
    explicit OSBoolean(bool value, bool immortal = false) : OSObject(immortal), value_(value) {}
    bool isTrue() const { return value_; }
    bool getValue() const { return value_; }
    static OSBoolean* trueInstance() { static OSBoolean t(true, true); return &t; }
    static OSBoolean* falseInstance() { static OSBoolean f(false, true); return &f; }
private:
    bool value_;
};

#define kOSBooleanTrue (OSBoolean::trueInstance())
#define kOSBooleanFalse (OSBoolean::falseInstance())

class OSNumber : public OSObject {
public:
    explicit OSNumber(uint64_t value) : value_(value) {}
    static OSNumber* withNumber(uint64_t value, unsigned) { return new OSNumber(value); }
    uint64_t unsigned64BitValue() const { return value_; }
    uint32_t unsigned32BitValue() const { return static_cast<uint32_t>(value_); }
private:
    uint64_t value_;
};

class OSString : public OSObject {
public:
    explicit OSString(const char* s) : value_(s ? s : "") {}
    static OSString* withCString(const char* s) { return new OSString(s); }
    bool isEqualTo(const char* s) const { return s && value_ == s; }
    const char* getCStringNoCopy() const { return value_.c_str(); }
private:
    std::string value_;
};

class OSArray : public OSObject {
public:
    static OSArray* withCapacity(unsigned) { return new OSArray(); }
    bool setObject(OSObject* obj) {
        if (!obj) return false;
        obj->retain();
        items_.push_back(obj);
        return true;
    }
    unsigned getCount() const { return static_cast<unsigned>(items_.size()); }
    OSObject* getObject(unsigned i) const { return i < items_.size() ? items_[i] : nullptr; }
    void free() override {
        for (OSObject* item : items_) item->release();
        items_.clear();
        OSObject::free();
    }
private:
    std::vector<OSObject*> items_;
};

class OSDictionary : public OSObject {
public:
    static OSDictionary* withCapacity(unsigned) { return new OSDictionary(); }
    bool setObject(const char* key, OSObject* obj) {
        if (!key || !obj) return false;
        obj->retain();
        auto it = entries_.find(key);
        if (it != entries_.end()) it->second->release();
        entries_[key] = obj;
        return true;
    }
    OSObject* getObject(const char* key) const {
        if (!key) return nullptr;
        auto it = entries_.find(key);
        return it == entries_.end() ? nullptr : it->second;
    }
    unsigned getCount() const { return static_cast<unsigned>(entries_.size()); }
    void free() override {
        for (auto& kv : entries_) kv.second->release();
        entries_.clear();
        OSObject::free();
    }
private:
    std::map<std::string, OSObject*> entries_;
};

class IOMemoryDescriptor : public OSObject {
public:
    virtual size_t getLength() const = 0;
    virtual size_t writeBytes(size_t offset, const void* bytes, size_t len) = 0;
    virtual size_t readBytes(size_t offset, void* bytes, size_t len) = 0;
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    explicit IOBufferMemoryDescriptor(size_t capacity) : buffer_(capacity, 0), length_(capacity) {}
    static IOBufferMemoryDescriptor* withCapacity(size_t capacity, IODirection) {
        return new IOBufferMemoryDescriptor(capacity);
    }
    static IOBufferMemoryDescriptor* withBytes(const void* bytes, size_t len, IODirection) {
        auto* desc = new IOBufferMemoryDescriptor(len);
        if (bytes && len) std::memcpy(desc->buffer_.data(), bytes, len);
        return desc;
    }
    void* getBytesNoCopy() { return buffer_.empty() ? nullptr : buffer_.data(); }
    size_t getLength() const override { return length_; }
    void setLength(size_t len) {
        if (len > buffer_.size()) buffer_.resize(len, 0);
        length_ = len;
    }
    size_t writeBytes(size_t offset, const void* bytes, size_t len) override {
        if (offset > length_ || len > length_ - offset) return 0;
        if (len) std::memcpy(buffer_.data() + offset, bytes, len);
        return len;
    }
    size_t readBytes(size_t offset, void* bytes, size_t len) override {
        if (offset > length_ || len > length_ - offset) return 0;
        if (len) std::memcpy(bytes, buffer_.data() + offset, len);
        return len;
    }
private:
    std::vector<uint8_t> buffer_;
    size_t length_ {0};
};

class IOWorkLoop;

class IOEventSource : public OSObject {
public:
    explicit IOEventSource(OSObject* owner) : owner_(owner) {}
    IOWorkLoop* getWorkLoop() const { return work_loop_; }
    virtual void checkForWork() {}
protected:
    friend class IOWorkLoop;
    OSObject* owner_ {nullptr};
    IOWorkLoop* work_loop_ {nullptr};
};

class IOWorkLoop : public OSObject {
public:
    IOWorkLoop() {
        ++liveWorkLoops();
        worker_ = std::thread([this] { runWorker(); });
    }
    static IOWorkLoop* workLoop() {
        int remaining = failOnCall().load(std::memory_order_acquire);
        while (remaining > 0) {
            if (failOnCall().compare_exchange_weak(remaining, remaining - 1, std::memory_order_acq_rel)) {
                if (remaining == 1) return nullptr;
                break;
            }
        }
        return new IOWorkLoop();
    }
    static std::atomic<int>& liveWorkLoops() {
        static std::atomic<int> count {0};
        return count;
    }
    static std::atomic<int>& failOnCall() {
        static std::atomic<int> nth {0};
        return nth;
    }

    void closeGate() { gate_.lock(); }
    void openGate() { gate_.unlock(); }
    bool tryCloseGateFor(std::chrono::milliseconds timeout) { return gate_.try_lock_for(timeout); }

    IOReturn addEventSource(IOEventSource* source) {
        if (!source) return kIOReturnBadArgument;
        std::lock_guard<std::recursive_timed_mutex> g(gate_);
        source->retain();
        source->work_loop_ = this;
        sources_.push_back(source);
        return kIOReturnSuccess;
    }

    IOReturn removeEventSource(IOEventSource* source) {
        if (!source) return kIOReturnBadArgument;
        std::lock_guard<std::recursive_timed_mutex> g(gate_);
        auto it = std::find(sources_.begin(), sources_.end(), source);
        if (it != sources_.end()) {
            sources_.erase(it);
            source->work_loop_ = nullptr;
            source->release();
        }
        return kIOReturnSuccess;
    }

    void signalWorkAvailable() {
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            work_pending_ = true;
        }
        wake_cv_.notify_one();
    }

    void free() override {
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            stopping_ = true;
        }
        wake_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        for (IOEventSource* src : sources_) {
            src->work_loop_ = nullptr;
            src->release();
        }
        sources_.clear();
        --liveWorkLoops();
        OSObject::free();
    }

private:
    void runWorker() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(wake_mutex_);
                wake_cv_.wait(lock, [this] { return work_pending_ || stopping_; });
                if (stopping_) return;
                work_pending_ = false;
            }
            std::lock_guard<std::recursive_timed_mutex> g(gate_);
            std::vector<IOEventSource*> snapshot = sources_;
            for (IOEventSource* src : snapshot) src->retain();
            for (IOEventSource* src : snapshot) {
                if (src->work_loop_ == this) src->checkForWork();
                src->release();
            }
        }
    }

    std::recursive_timed_mutex gate_;
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    bool work_pending_ {false};
    bool stopping_ {false};
    std::vector<IOEventSource*> sources_;
    std::thread worker_;
};

class IOCommandGate : public IOEventSource {
public:
    using Action = IOReturn (*)(OSObject*, void*, void*, void*, void*);
    explicit IOCommandGate(OSObject* owner) : IOEventSource(owner) {}
    static IOCommandGate* commandGate(OSObject* owner) { return new IOCommandGate(owner); }
    IOReturn runAction(Action action, void* arg0 = nullptr, void* arg1 = nullptr,
                       void* arg2 = nullptr, void* arg3 = nullptr) {
        if (!work_loop_ || !action) return kIOReturnNotReady;
        work_loop_->closeGate();
        IOReturn result = action(owner_, arg0, arg1, arg2, arg3);
        work_loop_->openGate();
        return result;
    }
};

using IOInterruptEventAction = void (*)(OSObject*, class IOInterruptEventSource*, int);

class IOInterruptEventSource : public IOEventSource {
public:
    IOInterruptEventSource(OSObject* owner, IOInterruptEventAction action)
        : IOEventSource(owner), action_(action) {}
    static IOInterruptEventSource* interruptEventSource(OSObject* owner, IOInterruptEventAction action) {
        return new IOInterruptEventSource(owner, action);
    }
    void enable() {
        enabled_.store(true, std::memory_order_release);
        if (pending_.load(std::memory_order_acquire) && work_loop_)
            work_loop_->signalWorkAvailable();
    }
    void disable() { enabled_.store(false, std::memory_order_release); }
    void interruptOccurred(void*, class IOService*, int) {
        pending_.fetch_add(1, std::memory_order_acq_rel);
        if (enabled_.load(std::memory_order_acquire) && work_loop_)
            work_loop_->signalWorkAvailable();
    }
    void checkForWork() override {
        if (!enabled_.load(std::memory_order_acquire)) return;
        int count = pending_.exchange(0, std::memory_order_acq_rel);
        if (count > 0 && action_) action_(owner_, this, count);
    }
private:
    IOInterruptEventAction action_ {nullptr};
    std::atomic<bool> enabled_ {false};
    std::atomic<int> pending_ {0};
};

class IOTimerEventSource : public IOEventSource {
public:
    using Action = void (*)(OSObject*, IOTimerEventSource*);
    IOTimerEventSource(OSObject* owner, Action action) : IOEventSource(owner), action_(action) {}
    static IOTimerEventSource* timerEventSource(OSObject* owner, Action action) {
        return new IOTimerEventSource(owner, action);
    }
    IOReturn setTimeoutMS(UInt32 ms) { timeout_ms_ = ms; return kIOReturnSuccess; }
    void cancelTimeout() { timeout_ms_ = 0; }
    void fireForTest() { if (action_) action_(owner_, this); }
private:
    Action action_ {nullptr};
    UInt32 timeout_ms_ {0};
};

class IORegistryEntry : public OSObject {
public:
    void setName(const char* name) {
        std::lock_guard<std::mutex> lock(prop_mutex_);
        name_ = name ? name : "";
    }
    std::string nameString() const {
        std::lock_guard<std::mutex> lock(prop_mutex_);
        return name_;
    }
    bool setProperty(const char* key, bool value) {
        return setProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse);
    }
    bool setProperty(const char* key, unsigned long long value, unsigned bits) {
        OSNumber* num = OSNumber::withNumber(value, bits);
        bool ok = setProperty(key, num);
        num->release();
        return ok;
    }
    bool setProperty(const char* key, const char* value) {
        OSString* str = OSString::withCString(value);
        bool ok = setProperty(key, str);
        str->release();
        return ok;
    }
    bool setProperty(const char* key, OSObject* obj) {
        if (!key || !obj) return false;
        std::lock_guard<std::mutex> lock(prop_mutex_);
        obj->retain();
        auto it = props_.find(key);
        if (it != props_.end()) it->second->release();
        props_[key] = obj;
        return true;
    }
    OSObject* getProperty(const char* key) const {
        if (!key) return nullptr;
        std::lock_guard<std::mutex> lock(prop_mutex_);
        auto it = props_.find(key);
        return it == props_.end() ? nullptr : it->second;
    }
    void removeProperty(const char* key) {
        if (!key) return;
        std::lock_guard<std::mutex> lock(prop_mutex_);
        auto it = props_.find(key);
        if (it != props_.end()) {
            it->second->release();
            props_.erase(it);
        }
    }
    uint64_t uintProperty(const char* key, uint64_t fallback = 0) const {
        std::lock_guard<std::mutex> lock(prop_mutex_);
        auto it = props_.find(key);
        if (it == props_.end()) return fallback;
        auto* num = dynamic_cast<OSNumber*>(it->second);
        return num ? num->unsigned64BitValue() : fallback;
    }
    bool boolProperty(const char* key, bool fallback = false) const {
        std::lock_guard<std::mutex> lock(prop_mutex_);
        auto it = props_.find(key);
        if (it == props_.end()) return fallback;
        auto* b = dynamic_cast<OSBoolean*>(it->second);
        return b ? b->getValue() : fallback;
    }
    void collectChildren(std::vector<IORegistryEntry*>& out, bool recursive) const {
        std::vector<IORegistryEntry*> local;
        {
            std::lock_guard<std::mutex> lock(tree_mutex_);
            local = children_;
            for (IORegistryEntry* child : local) child->retain();
        }
        for (IORegistryEntry* child : local) {
            out.push_back(child);
            if (recursive) child->collectChildren(out, true);
        }
    }
    std::vector<IORegistryEntry*> childrenSnapshot() const {
        std::lock_guard<std::mutex> lock(tree_mutex_);
        return children_;
    }
    void free() override {
        for (auto& kv : props_) kv.second->release();
        props_.clear();
        for (IORegistryEntry* child : children_) child->release();
        children_.clear();
        OSObject::free();
    }

protected:
    void addChildEntry(IORegistryEntry* child) {
        std::lock_guard<std::mutex> lock(tree_mutex_);
        child->retain();
        children_.push_back(child);
    }
    void removeChildEntry(IORegistryEntry* child) {
        bool removed = false;
        {
            std::lock_guard<std::mutex> lock(tree_mutex_);
            auto it = std::find(children_.begin(), children_.end(), child);
            if (it != children_.end()) {
                children_.erase(it);
                removed = true;
            }
        }
        if (removed) child->release();
    }

private:
    mutable std::mutex prop_mutex_;
    std::string name_;
    std::map<std::string, OSObject*> props_;
    mutable std::mutex tree_mutex_;
    std::vector<IORegistryEntry*> children_;
};

class IORegistryIterator : public OSObject {
public:
    static IORegistryIterator* iterateOver(IORegistryEntry* root, const void*, IOOptionBits options) {
        auto* it = new IORegistryIterator();
        if (root) root->collectChildren(it->entries_, (options & kIORegistryIterateRecursively) != 0);
        return it;
    }
    IORegistryEntry* getNextObject() {
        return index_ < entries_.size() ? entries_[index_++] : nullptr;
    }
    void free() override {
        for (IORegistryEntry* e : entries_) e->release();
        entries_.clear();
        OSObject::free();
    }
private:
    std::vector<IORegistryEntry*> entries_;
    size_t index_ {0};
};

class IOService : public IORegistryEntry {
public:
    virtual IOService* probe(IOService*, SInt32*) { return this; }
    virtual bool attach(IOService* provider) {
        if (!provider || provider_) return false;
        provider_ = provider;
        provider->addChildEntry(this);
        return true;
    }
    virtual void detach(IOService* provider) {
        if (provider && provider_ == provider) {
            provider_ = nullptr;
            provider->removeChildEntry(this);
        }
    }
    virtual bool start(IOService*) {
        started_ = true;
        inactive_ = false;
        return true;
    }
    virtual void stop(IOService*) { started_ = false; }
    virtual IOWorkLoop* getWorkLoop() const {
        return provider_ ? provider_->getWorkLoop() : nullptr;
    }
    virtual IOReturn message(UInt32, IOService*, void* = nullptr) { return kIOReturnUnsupported; }
    virtual IOReturn messageClients(UInt32, void* = nullptr) { return kIOReturnSuccess; }
    virtual IOReturn setProperties(OSObject*) { return kIOReturnUnsupported; }
    virtual IOReturn setPowerState(unsigned long, IOService*) { return kIOReturnSuccess; }
    IOService* getProvider() const { return provider_; }
    bool isInactive() const { return inactive_; }
    void registerService() { registered_ = true; }

private:
    IOService* provider_ {nullptr};
    bool started_ {false};
    bool inactive_ {false};
    bool registered_ {false};
};

class IOUserClient : public IOService {
public:
    static IOReturn clientHasPrivilege(task_t, const char*) { return kIOReturnSuccess; }
};

class IOHIDDevice : public IOService {
public:
    bool start(IOService* provider) override {
        if (!IOService::start(provider)) return false;
        if (!handleStart(provider)) {
            IOService::stop(provider);
            return false;
        }
        IOWorkLoop* wl = getWorkLoop();
        if (!wl) {
            handleStop(provider);
            IOService::stop(provider);
            return false;
        }
        wl->retain();
        hid_work_loop_ = wl;
        hid_started_.store(true, std::memory_order_release);
        return true;
    }

    void stop(IOService* provider) override {
        hid_started_.store(false, std::memory_order_release);
        handleStop(provider);
        OSSafeReleaseNULL(hid_work_loop_);
        IOService::stop(provider);
    }

    virtual bool handleStart(IOService*) { return true; }
    virtual void handleStop(IOService*) {}

    // Matches IOHIDFamily IOHIDDevice::handleReport -> IOHIDEventSource::lock
    // (25G241): closes the gate of the work loop bound in IOHIDDevice::start.
    IOReturn handleReport(IOMemoryDescriptor* report,
                          IOHIDReportType reportType = kIOHIDReportTypeInput,
                          IOOptionBits = 0) {
        if (!hid_started_.load(std::memory_order_acquire) || !hid_work_loop_)
            return kIOReturnNotReady;
        if (!report || reportType != kIOHIDReportTypeInput)
            return kIOReturnBadArgument;
        hid_work_loop_->closeGate();
        std::vector<uint8_t> copy(report->getLength(), 0);
        if (!copy.empty() && report->readBytes(0, copy.data(), copy.size()) != copy.size()) {
            hid_work_loop_->openGate();
            return kIOReturnBadArgument;
        }
        {
            std::lock_guard<std::mutex> lock(reports_mutex_);
            delivered_reports_.push_back(std::move(copy));
        }
        reports_cv_.notify_all();
        hid_work_loop_->openGate();
        return kIOReturnSuccess;
    }

    virtual IOReturn getReport(IOMemoryDescriptor*, IOHIDReportType, IOOptionBits) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn setReport(IOMemoryDescriptor*, IOHIDReportType, IOOptionBits = 0) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor**) const = 0;
    virtual OSString* newTransportString() const { return nullptr; }
    virtual OSString* newManufacturerString() const { return nullptr; }
    virtual OSNumber* newVendorIDNumber() const { return nullptr; }
    virtual OSNumber* newProductIDNumber() const { return nullptr; }
    virtual OSNumber* newLocationIDNumber() const { return nullptr; }
    virtual OSNumber* newCountryCodeNumber() const { return nullptr; }
    virtual OSNumber* newVersionNumber() const { return nullptr; }
    virtual OSString* newProductString() const { return nullptr; }

    bool waitForReportCount(size_t expected, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(reports_mutex_);
        return reports_cv_.wait_for(lock, timeout,
            [this, expected] { return delivered_reports_.size() >= expected; });
    }
    std::vector<std::vector<uint8_t>> deliveredReports() const {
        std::lock_guard<std::mutex> lock(reports_mutex_);
        return delivered_reports_;
    }

    void free() override {
        OSSafeReleaseNULL(hid_work_loop_);
        IOService::free();
    }

private:
    IOWorkLoop* hid_work_loop_ {nullptr};
    std::atomic<bool> hid_started_ {false};
    mutable std::mutex reports_mutex_;
    std::condition_variable reports_cv_;
    std::vector<std::vector<uint8_t>> delivered_reports_;
};

#endif /* TYPECOVER_TEST_IOKIT_IOSERVICE_H */
