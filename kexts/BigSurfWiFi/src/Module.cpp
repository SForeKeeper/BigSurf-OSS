// SPDX-License-Identifier: BSD-3-Clause
#include <mach/kmod.h>
#include "StackRuntime.hpp"
bool bigsurfWifiModuleStart();
void bigsurfWifiModuleStop();
extern "C" {
extern kern_return_t _start(kmod_info_t *,void *);
extern kern_return_t _stop(kmod_info_t *,void *);
kern_return_t BigSurfWiFi_kern_start(kmod_info_t *,void *) {
    return StackRuntime::idle() && bigsurfWifiModuleStart()?KERN_SUCCESS:KERN_FAILURE;
}
kern_return_t BigSurfWiFi_kern_stop(kmod_info_t *,void *) {
    if(!StackRuntime::idle())return KERN_FAILURE;
    bigsurfWifiModuleStop();
    return KERN_SUCCESS;
}
#pragma GCC visibility push(default)
KMOD_EXPLICIT_DECL(org.bigsurf.BigSurfWiFi,"0.2.0",_start,_stop)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain=BigSurfWiFi_kern_start;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain=BigSurfWiFi_kern_stop;
__attribute__((visibility("hidden"))) int _kext_apple_cc=__APPLE_CC__;
}
