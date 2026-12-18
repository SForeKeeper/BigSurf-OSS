#pragma once
#include <IOKit/IOService.h>
#include "UapiGate.hpp"

// GFX0 child published for the AuxKC accelerator only while the D2 window is open.
// Platform calls use pointer arguments: Open(path, minor*, errno*),
// Ioctl(minor*, command*, data, errno*), Close(minor*). The transport supplies
// errno; the IOReturn reports whether the platform call itself was recognized.
// This is a kernel-only interface: the AuxKC user client must perform the same
// type, admin/root and 64-bit admission as D2 before Open. These calls only apply
// the transport gate and ioctl filtering, and do not authenticate the caller.
class BigSurfXeDrmNub : public IOService {
    OSDeclareDefaultStructors(BigSurfXeDrmNub)
public:
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *arg1, void *arg2, void *arg3, void *arg4) APPLE_KEXT_OVERRIDE;
};

namespace bsxe {

bool uapiDrmNubApply(UapiGateMode mode);

}  // namespace bsxe

// #107 S2 B3: build profile disp puts glue/xnu/uapi/kms on the include path; its hook routes the KMS bridge's
// selectors (bsxeKmsBind/Unbind, and the KMS bodies of the scanout selectors once xe probed display) to
// bsxe_kms_nub.cpp. Other profiles compile the nub unchanged.
#if __has_include(<bsxe_kms_nub_hook.h>)
#include <bsxe_kms_nub_hook.h>
#else
#define BSXE_KMS_NUB_DISPATCH(function, a)
#endif
