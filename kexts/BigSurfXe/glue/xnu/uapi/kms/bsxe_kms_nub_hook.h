// SPDX-License-Identifier: MIT
// #107 S2 B3: on the include path in build profile disp only (build-config include set kms_cxx). Included by
// BigSurfXeDrmNub.hpp; BSXE_KMS_NUB_DISPATCH runs first in BigSurfXeDrmNub::callPlatformFunction.
#pragma once
#include <IOKit/IOReturn.h>

namespace bsxe {

// glue/xnu/uapi/bsxe_kms_nub.cpp: true when the call was a KMS selector, with *ret its result.
bool kmsNubCall(const char *function, void *a, IOReturn *ret);

}  // namespace bsxe

#define BSXE_KMS_NUB_DISPATCH(function, a) \
    { IOReturn kmsRet_; if (bsxe::kmsNubCall(function, a, &kmsRet_)) return kmsRet_; }
