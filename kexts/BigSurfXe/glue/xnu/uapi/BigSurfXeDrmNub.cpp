#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include "BigSurfXeDrmNub.hpp"
#include "bsxe_scanout.h"
#include "bsxe_surface_fence.h"
#include "bsxe_boost.h"
#include "bsxe_busy.h"
#include "bsxe_platform.hpp"
#include "../../stages/bsxe_stage_xe.h"
#include "nmx_xnu.h"

OSDefineMetaClassAndStructors(BigSurfXeDrmNub, IOService)

IOReturn BigSurfXeDrmNub::callPlatformFunction(const OSSymbol *name, bool wait,
                                               void *a, void *b, void *c, void *d) {
    const char *function = static_cast<const OSString *>(name)->getCStringNoCopy(); BSXE_KMS_NUB_DISPATCH(function, a)
    if (strcmp(function, "bsxeDrmOpen") == 0) {
        if (!a || !b || !c) return kIOReturnBadArgument;
        *static_cast<int *>(c) = nmx_xnu_uc_open(static_cast<const char *>(a), static_cast<int *>(b));
        return kIOReturnSuccess;
    }
    if (strcmp(function, "bsxeDrmIoctl") == 0) {
        if (!a || !b || !d) return kIOReturnBadArgument;
        *static_cast<int *>(d) = nmx_xnu_uc_ioctl(*static_cast<int *>(a), *static_cast<unsigned long *>(b), c);
        return kIOReturnSuccess;
    }
    if (strcmp(function, "bsxeDrmClose") == 0) {
        if (!a) return kIOReturnBadArgument;
        nmx_xnu_uc_close(*static_cast<int *>(a));
        return kIOReturnSuccess;
    }
    // D4a (#100): the display's wait on a surface's write fence (glue/include/bsxe_surface_fence.h)
    if (strcmp(function, "bsxeSurfaceWaitArm") == 0) {
        auto *w = static_cast<BsxeSurfaceWait *>(a);
        if (!w || w->version != BSXE_SURFACE_WAIT_VERSION) return kIOReturnBadArgument;
        return bsxe_surface_wait_arm(w) == 0 ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    if (strcmp(function, "bsxeSurfaceWaitEnd") == 0) {
        if (!a) return kIOReturnBadArgument;
        bsxe_surface_wait_end(a);
        return kIOReturnSuccess;
    }
    // #100 D4 drag stage 1b: the GT frequency for the display's trace
    if (strcmp(function, "bsxeGtFreq") == 0) {
        auto *f = static_cast<BsxeGtFreq *>(a);
        if (!f || f->version != BSXE_GT_FREQ_VERSION) return kIOReturnBadArgument;
        unsigned int freq[5] = {};
        const int err = bsxe_sx_gt_freq(0, f->limits != 0, freq);
        if (err == -ENODEV || err == -ERANGE) return kIOReturnNotReady;
        f->act = freq[0]; f->min = freq[1]; f->max = freq[2]; f->rpe = freq[3]; f->rp0 = freq[4];
        f->err = err;
        return kIOReturnSuccess;
    }
    // #1050: GPU busy time for BigSurfAccel's registry properties; the caller is a registry reader's thread
    if (strcmp(function, "bsxeClientBusy") == 0) {
        auto *q = static_cast<BsxeClientBusy *>(a);
        if (!q || q->version != BSXE_CLIENT_BUSY_VERSION) return kIOReturnBadArgument;
        q->err = bsxe_uapi_client_busy(q->minor, &q->reading);
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, a, b, c, d);
}

namespace bsxe {

// Command gate owns this reference. Termination recursively withdraws matched clients;
// their retained providers keep the nub alive until outstanding client calls finish.
static BigSurfXeDrmNub *gDrmNub;

bool uapiDrmNubApply(UapiGateMode mode) {
    bsxe_boost_gate(mode == UapiGateMode::Open);  // #109 O6: the enable flag only; never sleeps on xe
    if (mode != UapiGateMode::Open) {
        bsxe_surface_fence_reset();
        BigSurfXeDrmNub *nub = gDrmNub;
        gDrmNub = nullptr;
        if (nub) {
            nub->removeProperty("bigsurfxe-claimed");
            nub->terminate();
            nub->release();
        }
        return true;
    }
    IOPCIDevice *gfx = pciBound();
    if (!gfx) return false;
    BigSurfXeDrmNub *nub = OSTypeAlloc(BigSurfXeDrmNub);
    if (!nub) return false;
    if (!nub->init()) { nub->release(); return false; }
    if (!nub->setProperty("bigsurfxe-claimed", true) || !nub->attach(gfx)) {
        nub->release();
        return false;
    }
    if (!nub->start(gfx)) {
        nub->detach(gfx);
        nub->release();
        return false;
    }
    gDrmNub = nub;
    nub->registerService();
    return true;
}

}  // namespace bsxe
