// SPDX-License-Identifier: MIT
// D3.5 DRM client: same admission and core as D2, with the transport on the retained GFX0 nub.
//
// #1050, per-process GPU time. Activity Monitor's % GPU column comes from SafeEjectGPU.framework
// (-[SafeEjectGPUSession apps], 25G241): for each child of the accelerator in the service plane that conforms to
// IOAccelSubmitter2 it parses "IOUserClientCreator" ("pid %lu, %[^\n]", which IOKit sets on every user client),
// adds up the "accumulatedGPUTime" numbers per pid and keeps the largest "lastSubmittedTime", both in
// mach_absolute_time units. The family counts them for its own contexts from their command buffers' fences.
// A Metal process's GPU work does not pass through those: it is this client's ioctls to xe. So the client is an
// IOAccelSubmitter2 (class declaration: BigSurfAccelClasses.hpp, members: DrmClientMembers.hpp), and after
// IOAccelSubmitter2::start has published the two keys as zero numbers, publishBusy replaces them with
// BigSurfClientTime serializers that read the open's run time from xe when the registry is read
// (GpuBusy.hpp). Nothing is counted on the ioctl path.
//
// The family never sees this client as a submitter: it reaches an IOAccelSubmitter2 only through a fence or a
// channel the submitter handed it (IOAccelEventFence::init, IOAccelFenceMachine::addEventFence, 25G241), and this
// client creates neither. Its five pure slots are therefore never called; they answer as a client without a GPU
// task does.
#include "Accel.hpp"
#include "GpuBusy.hpp"
#include <IOKit/IOUserClient.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>

extern "C" int kauth_cred_issuser(kauth_cred_t);
using namespace bsxe;

// One open's GPU time, shared by the client and its two registry properties.
//
// Its own object because a registry reader can hold a property past the client's life: a property read
// (is_io_registry_entry_get_property_bin_buf, kernel 25G241) takes the object with IORegistryEntry::copyProperty,
// which retains it, and serializes it with no lock of the entry held, so a BigSurfClientTime may be asked after
// the client was freed. Each BigSurfClientTime retains this object, and this object retains the nub.
//
// lock_ guards every field after create and is held across the nub's reading. close() therefore returns only
// when no reading is in flight, and none starts afterwards: the client calls it before it closes the open, so a
// reading never names a minor that xe has handed to another open.
class BigSurfClientBusy : public OSObject {
    OSDeclareDefaultStructors(BigSurfClientBusy)
public:
    // nub: the DRM nub, retained here. minor: the client's open (DrmClientCore::minor after start).
    static BigSurfClientBusy *create(IOService *nub, int minor);
    void free() override;
    // Both times in mach_absolute_time units, after a new reading when one is due. Registry reader's thread;
    // may sleep.
    void read(uint64_t &accumulated, uint64_t &lastSubmitted);
    // The client is closing its open; the times stay at their last reading. May sleep behind a reading.
    void close();
private:
    IOLock *lock_;
    IOService *nub_;
    int minor_;
    bool closed_;
    bool sampled_;             // sampledNs_ is set
    uint64_t sampledNs_;       // bsaccel::busyNowNs() of the last reading asked of the nub
    uint64_t busyNs_;          // the open's run time at the last reading that had one; never falls
    uint64_t lastSubmitted_;   // mach_absolute_time of the last reading that found busyNs_ advanced; 0 none yet
};
OSDefineMetaClassAndStructors(BigSurfClientBusy, OSObject)

BigSurfClientBusy *BigSurfClientBusy::create(IOService *nub, int minor)
{
    auto *busy = OSTypeAlloc(BigSurfClientBusy);
    if (!busy) return nullptr;
    busy->lock_ = IOLockAlloc();
    if (!busy->lock_) { busy->release(); return nullptr; }
    busy->nub_ = nub;
    busy->nub_->retain();
    busy->minor_ = minor;
    return busy;
}

void BigSurfClientBusy::free()
{
    OSSafeReleaseNULL(nub_);
    if (lock_) IOLockFree(lock_);
    OSObject::free();
}

void BigSurfClientBusy::read(uint64_t &accumulated, uint64_t &lastSubmitted)
{
    IOLockLock(lock_);
    const uint64_t now = bsaccel::busyNowNs();
    // One reading serves both properties of a poll, and several readers at once (BSXE_BUSY_MIN_WINDOW_NS).
    if (!closed_ && (!sampled_ || now - sampledNs_ >= BSXE_BUSY_MIN_WINDOW_NS)) {
        bsxe_busy_reading reading = {};
        // The open's time on every engine class together: a process's GPU time, as the family's contexts count it.
        const uint64_t ns = bsaccel::readBusy(nub_, minor_, reading) ? bsxe_busy_reading_total(&reading) : 0;
        if (ns > busyNs_) {
            busyNs_ = ns;
            // The family stamps a context when it submits (IOAccelSubmitter2::updateLastSubmissionTime). Here
            // the nearest fact is that the open ran on the GPU between two readings.
            lastSubmitted_ = mach_absolute_time();
        }
        sampled_ = true;
        sampledNs_ = now;
    }
    nanoseconds_to_absolutetime(busyNs_, &accumulated);
    lastSubmitted = lastSubmitted_;
    IOLockUnlock(lock_);
}

void BigSurfClientBusy::close()
{
    IOLockLock(lock_);
    closed_ = true;
    IOLockUnlock(lock_);
}

// "accumulatedGPUTime" or "lastSubmittedTime" of one client: a property value that serializes as a 64-bit number
// computed at that moment.
//
// Its own class, not OSSerializer::forTarget: forTarget keeps a bare target pointer, and the target must outlive
// every copy of the property (BigSurfClientBusy, above); this object holds the reference and drops it in free.
// The registry calls serialize() of a value whose class its encoder does not write itself, which is how an
// OSSerializer is reached too (kernel 25G241: OSSerialize::binarySerializeInternal for a value inside the
// property table, is_io_registry_entry_get_property_bin_buf for one property).
class BigSurfClientTime : public OSObject {
    OSDeclareDefaultStructors(BigSurfClientTime)
public:
    static BigSurfClientTime *create(BigSurfClientBusy *busy, bool lastSubmitted);
    bool serialize(OSSerialize *s) const override;
    void free() override;
private:
    BigSurfClientBusy *busy_;   // retained
    bool lastSubmitted_;        // which of the two times this property is
};
OSDefineMetaClassAndStructors(BigSurfClientTime, OSObject)

BigSurfClientTime *BigSurfClientTime::create(BigSurfClientBusy *busy, bool lastSubmitted)
{
    auto *time = OSTypeAlloc(BigSurfClientTime);
    if (!time) return nullptr;
    time->busy_ = busy;
    time->busy_->retain();
    time->lastSubmitted_ = lastSubmitted;
    return time;
}

// Registry reader's thread, no lock of the registry held; may sleep in the reading.
bool BigSurfClientTime::serialize(OSSerialize *s) const
{
    uint64_t accumulated = 0, lastSubmitted = 0;
    busy_->read(accumulated, lastSubmitted);
    OSNumber *number = OSNumber::withNumber(lastSubmitted_ ? lastSubmitted : accumulated, 64);
    if (!number) return false;
    const bool ok = number->serialize(s);
    number->release();
    return ok;
}

void BigSurfClientTime::free()
{
    OSSafeReleaseNULL(busy_);
    OSObject::free();
}

namespace {
DrmClientCaller callerFacts(UInt32 type) {
    DrmClientCaller who{};
    who.type = type;
    kauth_cred_t cred = kauth_cred_get();
    who.root = kauth_cred_issuser(cred) != 0;
    int member = 0;
    who.admin = kauth_cred_ismember_gid(cred, static_cast<gid_t>(kDrmClientGidAdmin), &member) == 0 && member != 0;
    proc_t self = proc_self();
    who.is64 = self && proc_is64bit(self) != 0;
    if (self) proc_rele(self);
    return who;
}

// The NotAdmin exception: the display service on the bound head. The native DRM node and the
// fallback Xe provider retain their existing root/admin policy.
bool admittedDisplayClient(BigSurfAccel *accelerator, task_t task)
{
    if (!accelerator->fPresentationReady) return false;
    OSObject *display = IOUserClient::copyClientEntitlement(task, "com.apple.private.iokit.displayservice");
    bool allowed = display == kOSBooleanTrue;
    OSSafeReleaseNULL(display);
    return allowed;
}

IOReturn admitReturn(DrmClientAdmit a) {
    switch (a) {
    case DrmClientAdmit::Ok: return kIOReturnSuccess;
    case DrmClientAdmit::WrongType: return kIOReturnUnsupported;
    case DrmClientAdmit::Not64Bit: return kIOReturnBadArgument;
    case DrmClientAdmit::NotAdmin: return kIOReturnNotPrivileged;
    }
    return kIOReturnError;
}

IOReturn statusReturn(DrmClientStatus s) {
    switch (s) {
    case DrmClientStatus::Done: return kIOReturnSuccess;
    case DrmClientStatus::Unsupported: return kIOReturnUnsupported;
    case DrmClientStatus::BadArgument: return kIOReturnBadArgument;
    }
    return kIOReturnError;
}

// start()'s open errno as the IOServiceOpen result (T1's io_iokit.c and libdrm map these back).
IOReturn openReturn(int err) {
    switch (err) {
    case ENXIO: return kIOReturnOffline;
    case ENOENT: return kIOReturnNoDevice;
    case ENOMEM: return kIOReturnNoMemory;
    case ENFILE: return kIOReturnNoResources;
    case EINVAL: return kIOReturnBadArgument;
    default: return kIOReturnError;
    }
}

int opsOpen(void *ctx, const char *node, int *minor) {
    int err = ENXIO;
    auto *client = static_cast<IOAccelBigSurfDRMClient *>(ctx);
    IOReturn kr = client->nub()->callPlatformFunction("bsxeDrmOpen", false, const_cast<char *>(node), minor, &err, nullptr);
    return kr == kIOReturnSuccess ? err : ENXIO;
}
int opsIoctl(void *ctx, int minor, uint32_t cmd, void *data) {
    int err = ENXIO;
    unsigned long command = cmd;
    auto *client = static_cast<IOAccelBigSurfDRMClient *>(ctx);
    IOReturn kr = client->nub()->callPlatformFunction("bsxeDrmIoctl", false, &minor, &command, data, &err);
    return kr == kIOReturnSuccess ? err : ENXIO;
}
void opsClose(void *ctx, int minor) {
    auto *client = static_cast<IOAccelBigSurfDRMClient *>(ctx);
    client->nub()->callPlatformFunction("bsxeDrmClose", false, &minor, nullptr, nullptr, nullptr);
}
void *opsAlloc(void *, size_t bytes) { return IOMalloc(bytes); }
void opsRelease(void *, void *p, size_t bytes) { IOFree(p, bytes); }
void opsPause(void *) { IOSleep(1); }
}

IOReturn BigSurfAccel::newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler) {
    if (type != kDrmClientType) return IOGraphicsAccelerator2::newUserClient(task, securityID, type, handler);
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    const DrmClientAdmit admission = drmClientAdmit(callerFacts(type));
    if (admission != DrmClientAdmit::Ok &&
        (admission != DrmClientAdmit::NotAdmin || !admittedDisplayClient(this, task)))
        return admitReturn(admission);
    auto *client = OSTypeAlloc(IOAccelBigSurfDRMClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, securityID, type, nullptr)) { client->release(); return kIOReturnBadArgument; }
    if (!client->attach(this)) { client->release(); return kIOReturnUnsupported; }
    if (!client->start(this)) {
        IOReturn rc = openReturn(client->openError());
        client->detach(this);
        client->release();
        return rc;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool IOAccelBigSurfDRMClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties) {
    core_.init({opsOpen, opsIoctl, opsClose, opsAlloc, opsRelease, opsPause, this});
    nub_ = nullptr;  // the caller was admitted by newUserClient, the only place this client is created
    busy_ = nullptr;
    openError_ = ENXIO;
    if (!IOAccelSubmitter2::initWithTask(owningTask, securityID, type, properties)) return false;
    // Explicit, not inferred from the kext's dependencies: concurrent external methods (read side), clientClose and
    // clientDied exclusive (write side), setProperties unlocked (this client accepts none).
    setProperty("IOUserClientDefaultLocking", true);
    setProperty("IOUserClientDefaultLockingSetProperties", false);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", false);
    return true;
}

// IOAccelSubmitter2::start (25G241) is IOUserClient::start plus the two zero numbers "lastSubmittedTime" and
// "accumulatedGPUTime", which it keeps and its stop releases.
bool IOAccelBigSurfDRMClient::start(IOService *provider) {
    if (!IOAccelSubmitter2::start(provider)) return false;
    nub_ = provider->getProvider();
    if (!nub_) { IOAccelSubmitter2::stop(provider); return false; }
    nub_->retain();
    openError_ = core_.start();
    if (openError_ != 0) {
        nub_->release();
        nub_ = nullptr;
        IOAccelSubmitter2::stop(provider);
        return false;
    }
    publishBusy();
    return true;
}

// start, once the open exists: the open's GPU time takes the place of the family's two numbers. On an allocation
// failure the numbers stay and the process shows no GPU time; the client works without them.
void IOAccelBigSurfDRMClient::publishBusy() {
    busy_ = BigSurfClientBusy::create(nub_, core_.minor());
    if (!busy_) return;
    BigSurfClientTime *accumulated = BigSurfClientTime::create(busy_, false);
    BigSurfClientTime *lastSubmitted = BigSurfClientTime::create(busy_, true);
    if (accumulated && lastSubmitted) {
        setProperty("accumulatedGPUTime", accumulated);
        setProperty("lastSubmittedTime", lastSubmitted);
    }
    OSSafeReleaseNULL(accumulated);
    OSSafeReleaseNULL(lastSubmitted);
}

void IOAccelBigSurfDRMClient::stop(IOService *provider) {
    core_.revoke();
    IOAccelSubmitter2::stop(provider);
}

IOReturn IOAccelBigSurfDRMClient::clientClose() {
    // Before the open closes: afterwards xe may give its minor to another process's open.
    if (busy_) busy_->close();
    core_.close();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

// IOAccelSubmitter2's pure slots, never called for this client (the file header says why). IOAccelContext2
// (25G241) answers the three getters with its task, its GPU task object and its pid; this client has no GPU task
// object and takes no part in the family's hardware reset.
void *IOAccelBigSurfDRMClient::getOwningTask() const { return nullptr; }
void *IOAccelBigSurfDRMClient::getGPUTask() const { return nullptr; }
void IOAccelBigSurfDRMClient::getOwningTaskPid() const {}
void IOAccelBigSurfDRMClient::affectedByHardwareReset(bool, unsigned int) {}
bool IOAccelBigSurfDRMClient::shouldHardwareCommandNooped() { return false; }

IOReturn IOAccelBigSurfDRMClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                   IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args) return kIOReturnBadArgument;
    DrmClientCall c{};
    c.selector = selector;
    c.scalarIn = args->scalarInput;
    c.scalarInCount = args->scalarInputCount;
    c.structIn = args->structureInput;
    c.structInSize = args->structureInputSize;
    c.structInDescriptor = args->structureInputDescriptor != nullptr;
    c.scalarOut = args->scalarOutput;
    c.scalarOutCount = args->scalarOutputCount;
    c.structOut = args->structureOutput;
    c.structOutSize = args->structureOutputSize;
    c.structOutDescriptor = args->structureOutputDescriptor != nullptr;
    const DrmClientStatus s = core_.call(c);
    args->scalarOutputCount = c.scalarOutCount;
    args->structureOutputSize = c.structOutSize;
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    return statusReturn(s);
}

void IOAccelBigSurfDRMClient::free() {
    OSSafeReleaseNULL(busy_);
    if (nub_) nub_->release();
    IOAccelSubmitter2::free();
}

