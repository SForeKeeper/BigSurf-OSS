// SPDX-License-Identifier: MIT
// D2 (#98) uAPI glue, XNU side, internal header (profile d2 only): the one gate, open table and filter the device
// node transport (bsxe_devfs.cpp) owns, for the service seams and counters in bsxe_uapi.cpp.
#ifndef BSXE_UAPI_HPP
#define BSXE_UAPI_HPP

#include <stdint.h>

#include "OpenTable.hpp"
#include "UapiFilter.hpp"
#include "UapiGate.hpp"

namespace bsxe {

// Zeroed static storage (mode Closed); bsxe_devfs.cpp defines them.
extern UapiGate gUapiGate;

// Milliseconds and nanoseconds on the boot clock (mach_absolute_time, NullMoth's ktime_get): the gate's clock.
uint64_t uapiBootNs();
inline uint64_t uapiBootMs() { return uapiBootNs() / 1000000; }

// Node publication (bsxe_devfs.cpp): U's open body publishes /dev/dri/{renderD128,card0} through StageXe::uapiPublish
// (all or none: 0 or -ENXIO; also declared in StageCore.hpp); every gate mode but Open removes them.
int uapiNodesPublish();
void uapiNodesRemove();
// #610 H2.1: wakes the entries waiting for the gate to leave Suspended (after any mode change).
void uapiGateWake();

}  // namespace bsxe

#endif
