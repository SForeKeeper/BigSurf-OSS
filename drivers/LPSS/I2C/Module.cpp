#include <mach/kmod.h>
extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
#pragma GCC visibility push(default)
#define BIGSURF_MODULE(identifier) KMOD_EXPLICIT_DECL(identifier, "3.0.0", _start, _stop)
BIGSURF_MODULE(com.alexandred.VoodooI2C)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = nullptr;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = nullptr;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
