// SPDX-License-Identifier: MIT
// D2 (#98) BigSurfXeAccel and IOAccelBigSurfXeDRMClient, profile d2 only (BigSurfXeAccel.hpp; rules in
// glue/core/DrmClientCore.hpp).
//
// IOKit order this file relies on (xnu-12377 iokit/Kernel/IOUserClient.cpp is_io_service_open_extended): the MACF
// open-service check (App Sandbox: iokit-open-service) runs before newUserClient;
// newUserClient runs on the caller's thread (owningTask == current_task(), asserted there); the MACF user-client
// check (iokit-open-user-client) runs after start(), and a refusal there calls
// clientClose() and drops the client. So start() opens the node and a sandbox refusal closes it again at once.
// External methods run under the client's IORWLock read side (IOUserClientDefaultLocking, set here); IOServiceClose
// and the no-senders notification take the write side around clientClose/clientDied.
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>

#include "BigSurfXeAccel.hpp"
#include "bsxe_hooks.h"
#include "bsxe_service.hpp"
#include "nmx_xnu.h"

extern "C" int kauth_cred_issuser(kauth_cred_t cred);  // Unsupported.exports; not in Kernel.framework's headers

using namespace bsxe;

OSDefineMetaClassAndStructors(BigSurfXeAccel, IOService)
OSDefineMetaClassAndStructors(IOAccelBigSurfXeDRMClient, IOUserClient)

namespace {

// The caller of IOServiceOpen: this thread's credential and process. Read once per open, in newUserClient (the
// admission point; AUDIT-OV F-15): initWithTask and the transport's open (bsxeOpen with no proc) trust that result.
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

// ---- the transport (bsxe_devfs.cpp) ---------------------------------------------------------------------------------

int opsOpen(void *, const char *node, int *minor) { return nmx_xnu_uc_open(node, minor); }
int opsIoctl(void *, int minor, uint32_t cmd, void *data) { return nmx_xnu_uc_ioctl(minor, cmd, data); }
void opsClose(void *, int minor) { nmx_xnu_uc_close(minor); }
void *opsAlloc(void *, size_t bytes) { return IOMalloc(bytes); }
void opsRelease(void *, void *p, size_t bytes) { IOFree(p, bytes); }
void opsPause(void *) { IOSleep(1); }

const DrmClientOps kOps = {opsOpen, opsIoctl, opsClose, opsAlloc, opsRelease, opsPause, nullptr};

// The accelerator of this window: set by uapiAccelPrepare (worker, inside U's open body), taken by uapiAccelApply
// (command gate). A release during U's open body is the only overlap; the atomic exchange orders it, and an
// accelerator prepared after the withdrawal stays attached and unregistered (never findable).
BigSurfXeAccel *gAccel;
bool gRegistered;  // command gate only

}  // namespace

// ---- BigSurfXeAccel -------------------------------------------------------------------------------------------------

IOReturn BigSurfXeAccel::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                       IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    const IOReturn admitted = admitReturn(drmClientAdmit(callerFacts(type)));
    if (admitted != kIOReturnSuccess) return admitted;
    IOAccelBigSurfXeDRMClient *client = OSTypeAlloc(IOAccelBigSurfXeDRMClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnBadArgument;
    }
    if (!client->attach(this)) {
        client->release();
        return kIOReturnUnsupported;
    }
    if (!client->start(this)) {
        const IOReturn rc = openReturn(client->openError());
        client->detach(this);
        client->release();
        return rc;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// ---- IOAccelBigSurfXeDRMClient ------------------------------------------------------------------------------------

bool IOAccelBigSurfXeDRMClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties) {
    core_.init(kOps);  // the caller was admitted by newUserClient, the only place this client is created
    openError_ = ENXIO;
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    // Explicit, not inferred from the kext's dependencies: concurrent external methods (read side), clientClose and
    // clientDied exclusive (write side), setProperties unlocked (this client accepts none).
    setProperty("IOUserClientDefaultLocking", true);
    setProperty("IOUserClientDefaultLockingSetProperties", false);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", false);
    return true;
}

bool IOAccelBigSurfXeDRMClient::start(IOService *provider) {
    if (!IOUserClient::start(provider)) return false;
    openError_ = core_.start();
    if (openError_ != 0) {
        IOUserClient::stop(provider);
        return false;
    }
    return true;
}

void IOAccelBigSurfXeDRMClient::stop(IOService *provider) {
    core_.revoke();
    IOUserClient::stop(provider);
}

IOReturn IOAccelBigSurfXeDRMClient::clientClose() {
    core_.close();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

IOReturn IOAccelBigSurfXeDRMClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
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

// ---- window lifecycle ---------------------------------------------------------------------------------------------

namespace bsxe {

int32_t uapiAccelPrepare() {
    IOService *provider = serviceProvider();
    if (!provider) return -ENXIO;
    if (__atomic_load_n(&gAccel, __ATOMIC_ACQUIRE)) return 1;
    BigSurfXeAccel *accel = OSTypeAlloc(BigSurfXeAccel);
    if (!accel) return -ENOMEM;
    if (!accel->init()) {
        accel->release();
        return -ENOMEM;
    }
    if (!accel->attach(provider)) {
        accel->release();
        return -EIO;
    }
    if (!accel->start(provider)) {
        accel->detach(provider);
        accel->release();
        return -EIO;
    }
    BigSurfXeAccel *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gAccel, &expected, accel, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        accel->terminate();  // another prepare won (cannot happen: one U open per boot)
        accel->release();
    }
    return 1;
}

bool uapiAccelApply(UapiGateMode mode) {
    if (mode == UapiGateMode::Open) {
        BigSurfXeAccel *accel = __atomic_load_n(&gAccel, __ATOMIC_ACQUIRE);
        if (accel && !gRegistered) {
            gRegistered = true;
            accel->registerService();
        }
        return accel && gRegistered;
    }
    BigSurfXeAccel *accel = __atomic_exchange_n(&gAccel, static_cast<BigSurfXeAccel *>(nullptr), __ATOMIC_ACQ_REL);
    gRegistered = false;
    if (!accel) return true;
    accel->terminate();  // asynchronous: clients are stopped (revoked) on the termination thread
    accel->release();
    return true;
}

}  // namespace bsxe
