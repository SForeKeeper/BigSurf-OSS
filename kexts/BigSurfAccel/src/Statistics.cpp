// SPDX-License-Identifier: MIT
// BigSurfStatistics : IOAccelStatistics2 (#1050): "Device Utilization %" in the accelerator's
// "PerformanceStatistics".
//
// Readers of the key:
//   - SafeEjectGPU.framework, which Activity Monitor's GPU History calls. -[SafeEjectGPUSession
//     getPercentUtilization] (25G241) finds the service whose registry entry ID is the Metal device's registryID
//     (BigSurfAccel), takes its "PerformanceStatistics" dictionary and returns the floatValue of
//     "Device Utilization %".
//   - ioreg, and BigSurfAce's Status page (userspace/BigSurfAce/Daemon/StatusCollector.swift).
// AppleIntelICLGraphics publishes the key as a 32-bit number from 0 to 100, in the reads that reset
// (IGAccelStatistics::writePerformanceStats, 25G241); this does the same. The family's other keys of the
// dictionary come from IOAccelStatistics2 unchanged.
//
// The value is the busy share of the time since the previous read, of the engine class that was busiest: for
// each class, BigSurfXe's device busy sum (the run time of every DRM file on the class's engines, bsxe_busy.h) at
// this read, less the sum at the previous one, over the time between them times the class's engine count. Linux's
// readers show that share per class; this key is one number, and adding the classes would read 100 with the
// render and video engines half busy each.
//
// Nothing samples in between, so one read alone covers whatever interval went before it, and a reader that wants
// the load now reads twice; Activity Monitor polls. Linux's xe reports the same quantity the same way: fdinfo's
// drm-cycles is computed when the file is read, and a top-like reader divides two reads.
#include "Accel.hpp"
#include "GpuBusy.hpp"

// IOGraphicsAccelerator2::start (25G241) stores the result and calls its init(this); null fails the start.
OSObject *BigSurfAccel::newStatistics() { return OSTypeAlloc(BigSurfStatistics); }

// From IOGraphicsAccelerator2::start, on the accelerator's start thread, with the accelerator attached to the
// DRM nub. The lock and the nub are in place before the family's init publishes the properties: a read can come
// as soon as they exist. Without the lock (no memory) the key is left out and the family's keys still appear.
bool BigSurfStatistics::init(IOGraphicsAccelerator2 *accelerator)
{
    fBusyLock = IOLockAlloc();
    fNub = fBusyLock && accelerator ? accelerator->getProvider() : nullptr;
    if (fNub) fNub->retain();
    return IOAccelStatistics2::init(accelerator);
}

// The last release of the object. IOAccelStatistics2::free (25G241) returns without OSObject::free(): the
// object's memory stays, and the family's serializers on the accelerator still point at it. So fBusyLock is not
// freed either: a read that arrives after this takes it, finds no nub and reports 0.
void BigSurfStatistics::free()
{
    IOService *nub = nullptr;
    if (fBusyLock) {
        IOLockLock(fBusyLock);
        nub = fNub;
        fNub = nullptr;
        IOLockUnlock(fBusyLock);
    }
    OSSafeReleaseNULL(nub);
    IOAccelStatistics2::free();
}

// A registry read of "PerformanceStatistics" (reset) or "PerformanceStatisticsAccum" (not), on the reader's
// thread; IOAccelStatistics2::serialize_performance_stats holds no lock. May sleep in the nub's reading.
void BigSurfStatistics::writePerformanceStats(OSDictionary *stats, bool reset)
{
    IOAccelStatistics2::writePerformanceStats(stats, reset);
    if (!reset || !stats || !fBusyLock) return;

    // fBusyLock is held across the nub's reading so that each window closes on a busy sum taken after the
    // previous window's. Readers queue here for one walk of xe's files, a few per second at most.
    IOLockLock(fBusyLock);
    const uint64_t now = bsaccel::busyNowNs();
    if (bsxe_busy_window_due(&fWindow, now)) {
        bsxe_busy_reading busy = {};
        if (bsaccel::readBusy(fNub, BSXE_CLIENT_BUSY_DEVICE, busy)) bsxe_busy_window_close(&fWindow, now, &busy);
        else fWindow.percent = 0;   // no reading: xe is not serving userspace, so nothing runs; the window stays open
    }
    const uint32_t percent = fWindow.percent;
    IOLockUnlock(fBusyLock);

    OSNumber *number = OSNumber::withNumber(percent, 32);
    if (!number) return;
    stats->setObject("Device Utilization %", number);
    number->release();
}
