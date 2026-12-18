// BigSurfAccel kext module: MetaClasses, ABI records (one per subclass, read by inspect-accel-abi.py
// audit), the generated Tahoe trampolines and the kmod header.
#include <mach/kmod.h>
#include "Accel.hpp"

#define BSACCEL_DEFINE(Class, Base) OSDefineMetaClassAndStructors(Class, Base) BIGSURF_ACCEL_ABI(Class, Base);
BIGSURF_ACCEL_CLASSES(BSACCEL_DEFINE)

BIGSURF_TAHOE_FWD_DEFS

extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
#pragma GCC visibility push(default)
KMOD_EXPLICIT_DECL(org.bigsurf.Accel, "0.1.0", _start, _stop)
#pragma GCC visibility pop
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = nullptr;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = nullptr;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
