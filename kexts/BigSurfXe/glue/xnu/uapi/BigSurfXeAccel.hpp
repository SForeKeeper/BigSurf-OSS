// SPDX-License-Identifier: MIT
// D2 (#98) IOKit route to the render node for App-Sandboxed callers, profile d2 only (core rules in glue/core/DrmClientCore.hpp).
//
// BigSurfXeAccel is a plain IOService (PLAN-ADDENDA A-HW1-1). K3 made it an IOAccelerator (IOGraphicsFamily) so App
// Sandbox's system-graphics rules (iokit-open-service on registry class "IOAccelerator", iokit-open-user-client on
// connection "IOAccelerator") would admit it, but IOGraphicsFamily is not in the Boot KC: OpenCore links injected
// kexts against a symbol-only kernel stub for it, which has no vtables, so the subclass failed vtable patching and
// the kext was never injected (boot b12). Userland finds it by class name (IOServiceMatching("BigSurfXeAccel")),
// which an IOService base keeps. It has no IOAcceleratorFamily2 class and publishes no property of its own (no
// Metal, IOGPU, IOAccel* or IOUserClientClass key: newUserClient makes the client).
// Attached under the BigSurfXe service by sub-stage U's open body (uapiAccelPrepare), registerService()d when the
// uAPI gate opens and terminated when it is revoked (close) or frozen (quarantine, release): the provider is
// findable exactly while the window is open.
//
// IOAccelBigSurfXeDRMClient (type 'BSXD') is one open of dri/renderD128 through bsxe_devfs.cpp's gated entry points
// (nmx_xnu_uc_open/ioctl/close): an OpenTable record for the calling task, the same filter, counters and close rules
// as the device file. Clients stay after the provider is terminated, like open file descriptors of a removed node:
// their calls answer ENXIO and they close at IOServiceClose or when the owning task's port dies.
//
// Audit T-ABI-VTABLE compares the compiled subclass vtables with __ZTV9IOService and __ZTV12IOUserClient (kernel),
// and T-BOOTKC refuses any import from a family outside the Boot KC.
#ifndef BSXE_BIGSURFXEACCEL_HPP
#define BSXE_BIGSURFXEACCEL_HPP

#include <IOKit/IOUserClient.h>

#include "DrmClientCore.hpp"
#include "UapiGate.hpp"

class BigSurfXeAccel : public IOService {
    OSDeclareDefaultStructors(BigSurfXeAccel)

public:
    // The connection type and the caller decide first (kIOReturnUnsupported for another type, kIOReturnNotPrivileged
    // outside group admin, kIOReturnBadArgument for a 32-bit task), then one IOAccelBigSurfXeDRMClient is made,
    // initialised, attached and started here, as IOService::newUserClient would from IOUserClientClass.
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class IOAccelBigSurfXeDRMClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelBigSurfXeDRMClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    // IOUserClient::clientDied calls this once the owning task's port has no senders (IOKit holds the client's
    // write lock around both, so no external method runs concurrently).
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

    int openError() const { return openError_; }

private:
    bsxe::DrmClientCore core_;
    int openError_;
};

namespace bsxe {

// Sub-stage U's open body (worker): makes, attaches under the BigSurfXe service and starts the accelerator, not yet
// registered. 1 when it exists, else a negative errno (a window without it still serves the device file).
int32_t uapiAccelPrepare();

// From uapiGateSet under the command gate: Open registers the prepared accelerator, every other mode terminates it
// (asynchronously; no user entry is waited for).
bool uapiAccelApply(UapiGateMode mode);

}  // namespace bsxe

#endif
