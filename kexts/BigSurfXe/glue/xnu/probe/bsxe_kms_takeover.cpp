// SPDX-License-Identifier: MIT
// #107 S2 B4: DisplayEarly's RAM scanout block for E-DISP-INIT's
// hook (glue/xe/bsxe_kms_fb.c bsxe_initial_plane_fb). The same registry facts ProbeXnu::ramScanout reads
// (ProbeXnu.cpp:305-329), published by drivers/Display EarlyService before xe probes display; only a block in state
// "redirected" (ProbeCore ramMode Redirected) is a block the plane scans. #47 I2 (PLAN-xe-internal G2): also the
// alias binding of #103/#104 and the boot-arg window it must lie in. Build profile disp only.
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include "bsxe_kms_internal.h"
#include "bsxe_platform.hpp"

namespace {

uint64_t number(IORegistryEntry *e, const char *key) {
    OSNumber *n = OSDynamicCast(OSNumber, e->getProperty(key));
    return n ? n->unsigned64BitValue() : 0;
}

}  // namespace

extern "C" int bsxe_kms_ram_block(struct bsxe_kms_ram *out)
{
    *out = {};
    IOPCIDevice *gfx = bsxe::pciBound();
    OSIterator *it = gfx ? gfx->getChildIterator(gIOServicePlane) : nullptr;
    if (!it) return -ENOENT;
    int ret = -ENOENT;
    while (OSObject *o = it->getNextObject()) {
        IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
        if (!e || !e->metaCast("BigSurfDisplayEarly")) continue;
        OSString *state = OSDynamicCast(OSString, e->getProperty("BigSurfRamScanout"));
        if (!state || strcmp(state->getCStringNoCopy(), "redirected") != 0) break;
        *out = {number(e, "BigSurfRamScanoutGpu"), number(e, "BigSurfRamScanoutPhysical"),
                number(e, "BigSurfRamScanoutBytes"), number(e, "BigSurfRamScanoutAlias"),
                number(e, "BigSurfRamScanoutWindowBase"), number(e, "BigSurfRamScanoutWindowBytes")};
        ret = out->bytes && out->physical ? 0 : -ENOENT;
        if (ret) *out = {};
        break;
    }
    it->release();
    return ret;
}
