// SPDX-License-Identifier: MIT
// #1050 GPU usage: BigSurfAccel's side of BigSurfXe's busy-time reading. kexts/BigSurfXe/glue/include/bsxe_busy.h
// holds the record, the arithmetic and the reading's path through the xe kext (per-file run time from the context
// images' CTX_TIMESTAMP, Linux xe's fdinfo accounting).
//
// Two consumers. Both compute when a registry property is read, on the reader's thread, and never otherwise:
//   Statistics.cpp  "Device Utilization %" in the accelerator's "PerformanceStatistics" (Activity Monitor's GPU
//                   History, ioreg, BigSurfAce's Status page)
//   DrmClient.cpp   "accumulatedGPUTime" and "lastSubmittedTime" on each DRM client (Activity Monitor's % GPU)
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include "bsxe_busy.h"

namespace bsaccel {
constexpr const char *kClientBusySelector = "bsxeClientBusy";

// One reading from the DRM nub: minor is a DRM client's open, or BSXE_CLIENT_BUSY_DEVICE for the device's sums.
// false, with reading untouched, when the xe kext gives none: its userspace window is not open, the device is wedged,
// the reader was signalled while the device is suspended, or the nub predates the selector. May sleep (the nub
// enters xe's uAPI gate and takes xe mutexes), so the caller holds no spinlock and nothing the gate's close path
// takes.
inline bool readBusy(IOService *nub, int minor, bsxe_busy_reading &reading)
{
    BsxeClientBusy query = {};
    query.version = BSXE_CLIENT_BUSY_VERSION;
    query.minor = minor;
    if (!nub || nub->callPlatformFunction(kClientBusySelector, false, &query, nullptr, nullptr, nullptr) != kIOReturnSuccess ||
        query.err != 0)
        return false;
    reading = query.reading;
    return true;
}

// The clock the busy windows are measured on: mach_absolute_time in nanoseconds. It stops while the machine
// sleeps, as the GPU does.
inline uint64_t busyNowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
}  // namespace bsaccel
