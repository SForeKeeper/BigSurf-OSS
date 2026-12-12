// SPDX-License-Identifier: GPL-2.0-or-later
#include <mach/kmod.h>
extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
kern_return_t BigSurfBluetoothNative_kern_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t BigSurfBluetoothNative_kern_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
#pragma GCC visibility push(default)
KMOD_EXPLICIT_DECL(org.bigsurf.BigSurfBluetoothNative, "0.3.0", _start, _stop)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = BigSurfBluetoothNative_kern_start;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = BigSurfBluetoothNative_kern_stop;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
