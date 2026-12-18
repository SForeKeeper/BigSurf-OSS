// SPDX-License-Identifier: MIT
// IOAccelStatistics2 as IOAcceleratorFamily2 25G241 lays it out, for BigSurfStatistics (#1050). The vendored
// family headers (vendor/wtl) do not declare it.
//
// The object behind an accelerator's statistics properties. IOGraphicsAccelerator2::start takes it from the
// newStatistics() factory and calls init(accelerator); IOAccelStatistics2::init publishes "PerformanceStatistics",
// "PerformanceStatisticsAccum", "InternalStatistics", "InternalStatisticsAccm", "SurfaceList" and "AGCInfo" on the
// accelerator as OSSerializers whose target is this object, then returns setupIOReporters(). A registry read of
// "PerformanceStatistics" runs serialize_performance_stats(s, reset = true) on the reader's thread with no lock
// held: a fresh dictionary, writePerformanceStats(dict, reset), writeInternalStats(dict, reset), then the dictionary
// is serialized. "PerformanceStatisticsAccum" is the same with reset = false.
//
// Checked against the image: the virtuals below are the vtable's slots after OSObject's, in order
// (__ZTV18IOAccelStatistics2 +296 init .. +392 _RESERVEDIOAccelStatistics5, every one an exported definition; the
// audit of tools/inspect-accel-abi.py compares a subclass's vtable with abi/contract-25G241.json), the size is the
// MetaClass constructor's 0x68, and init stores its argument at +0x10. The mangled names carry no return type.
// What the image shows: init ends in a tail call to setupIOReporters, so the two share one, and
// IOGraphicsAccelerator2::start does not read it; serialize_performance_stats reads nothing back from
// writePerformanceStats or writeInternalStats. The report pair is declared as IOService's methods of the same
// names; this kext calls none of setupChannels, configureReport and updateReport.
#pragma once

#include <IOKit/IOService.h>   // IOReportChannelList
#include <libkern/c++/OSDictionary.h>

class IOGraphicsAccelerator2;

enum { kIOAccelStatistics2Size = 0x68 };
class IOAccelStatistics2 : public OSObject {
    OSDeclareDefaultStructors(IOAccelStatistics2);
public:
    using OSObject::init;
    virtual bool init(IOGraphicsAccelerator2 *accelerator);
    // Adds this driver's keys to a dictionary one read will return. reset: the read is "PerformanceStatistics",
    // whose counters cover the time since its previous read (AppleIntelICLGraphics IGAccelStatistics, 25G241,
    // computes its utilization keys only then).
    virtual void writePerformanceStats(OSDictionary *stats, bool reset);
    virtual void writeInternalStats(OSDictionary *stats, bool reset);
    virtual bool setupIOReporters();
    virtual void setupChannels();
    virtual IOReturn configureReport(IOReportChannelList *channels, unsigned int action, void *result, void *destination);
    virtual IOReturn updateReport(IOReportChannelList *channels, unsigned int action, void *result, void *destination);
    virtual void _RESERVEDIOAccelStatistics0();
    virtual void _RESERVEDIOAccelStatistics1();
    virtual void _RESERVEDIOAccelStatistics2();
    virtual void _RESERVEDIOAccelStatistics3();
    virtual void _RESERVEDIOAccelStatistics4();
    virtual void _RESERVEDIOAccelStatistics5();
    // Releases the two objects at +0x58 and +0x60 and returns without OSObject::free(): the family never
    // returns a statistics object's memory.
    void free() APPLE_KEXT_OVERRIDE;
protected:
    IOGraphicsAccelerator2 *fAccelerator;   // +0x10, set by init, not retained
private:
    uint8_t _opaque[kIOAccelStatistics2Size - 0x18];
};
static_assert(sizeof(IOAccelStatistics2) == kIOAccelStatistics2Size, "IOAccelStatistics2 must be 0x68 bytes");
