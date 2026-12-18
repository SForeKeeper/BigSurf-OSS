// SPDX-License-Identifier: BSD-3-Clause
#include <mach/kmod.h>
extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
// These must be defined: an undefined entry point links (dynamic_lookup),
// OpenCore resolves it to 0 and relocates it to the kext base, and OSKext::load
// then jumps there and panics (#59, first Surface attempt).
kern_return_t BE201WiFi_kern_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t BE201WiFi_kern_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
#pragma GCC visibility push(default)
KMOD_EXPLICIT_DECL(org.bigsurf.BE201WiFi, "0.1.0", _start, _stop)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = BE201WiFi_kern_start;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = BE201WiFi_kern_stop;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
