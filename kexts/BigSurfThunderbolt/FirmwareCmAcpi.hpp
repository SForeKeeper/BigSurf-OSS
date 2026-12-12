// IOKit binding for the boot-time firmware CM request. The status DWORD and
// ACPI transport result are independent. SCME in the driver's ACPI readout
// gives the mode STCM recorded on the controller.
#pragma once

#include "FirmwareCm.hpp"
#include "FirmwareCmTrial.hpp"
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>

namespace bstb { namespace fwcm {

struct SystemBus {
    IOACPIPlatformDevice *device;  // retained by BigSurfThunderbolt through start

    IOService &resources;
    IOPCIDevice *const *ports;
    const IOByteCount *express;
    uint8_t (*used)();
    uint8_t (*read)(uint8_t);
    uint8_t (*write)(uint8_t, uint8_t);
    PortSample samples[2][2] {};
    uint64_t ns[2] {};

    bool saveRecord(uint8_t &previous) const {
        if (!used()) return false; // An undecoded index/data pair also reads FF.
        previous = read(0xf4);
        return resources.setProperty("BigSurfFirmwareCmF4Previous", previous, 8);
    }

    uint8_t restoreRecord(uint8_t previous) const {
        return write(0xf4, previous);
    }

    void sample(bool before) {
        const unsigned phase = before ? 0 : 1;
        for (unsigned port = 0; port < 2; ++port)
            samples[phase][port] = samplePort(*ports[port], express[port]);
    }

    bool readSupport(uint32_t &support) const {
        return device && device->evaluateInteger("OSCP", &support) == kIOReturnSuccess;
    }

    void evaluate(const uint8_t (&uuid)[16], unsigned revision, unsigned count,
                  Capabilities caps, Reply &reply) {
        OSObject *args[] = {OSData::withBytes(uuid, sizeof(uuid)), OSNumber::withNumber(revision, 32),
                            OSNumber::withNumber(count, 32), OSData::withBytes(&caps, sizeof(caps))};
        if (args[0] && args[1] && args[2] && args[3]) {
            OSObject *object = nullptr;
            reply.ran = true;
            const bool apply = !(caps.status & QueryEnable);
            if (apply) absolutetime_to_nanoseconds(mach_absolute_time(), &ns[0]);
            reply.ioReturn = device->evaluateObject("_OSC", &object, args, 4);
            if (apply) absolutetime_to_nanoseconds(mach_absolute_time(), &ns[1]);
            if (reply.ioReturn == kIOReturnSuccess) {
                auto *data = OSDynamicCast(OSData, object);
                if (data) reply.decode(data->getBytesNoCopy(), data->getLength());
            }
            OSSafeReleaseNULL(object);
        } else {
            reply.ioReturn = kIOReturnNoMemory;
        }
        for (auto *arg : args) OSSafeReleaseNULL(arg);
    }
};

inline void publishPhase(IOService &service, const char *phase, const Reply &reply) {
    char property[32];
    snprintf(property, sizeof(property), "fwcm-%s-ran", phase);
    service.setProperty(property, reply.ran);
    if (reply.ran || reply.ioReturn) {
        snprintf(property, sizeof(property), "fwcm-%s-ioreturn", phase);
        service.setProperty(property, static_cast<uint32_t>(reply.ioReturn), 32);
    }
    if (reply.decoded) {
        snprintf(property, sizeof(property), "fwcm-%s-status", phase);
        service.setProperty(property, reply.words.status, 32);
        snprintf(property, sizeof(property), "fwcm-%s-support", phase);
        service.setProperty(property, reply.words.support, 32);
    }
}

// The boot argument is checked before any trial reads. DOCM acts platform-wide;
// restrict the power holds to the recorded CMSK=1 configuration and check WACT
// after the PM joins, because a pending _PS0/WFCC consumes the same mailbox.
template <class Io, class Nvs>
void start(IOService &service, IOACPIPlatformDevice *systemBus, IOACPIPlatformDevice *controller,
           Io &io, Nvs nvs, uint8_t (*used)(), uint8_t (*read)(uint8_t), uint8_t (*write)(uint8_t, uint8_t)) {
    uint32_t flag = 0;
    if (!PE_parse_boot_argn("bigsurf-tb-fwcm", &flag, sizeof(flag)) || flag != 1 ||
        io.nhi->getFunctionNumber() != 2) return;
    auto *resources = IOService::getResourceService();
    SystemBus acpi {systemBus, *resources, io.port, io.express, used, read, write};
    Handshake result {};
    PowerHold holds[3];
    UInt32 wake = 0;
    if (!claimBoot(*resources)) result.skip = "boot trial already claimed or unavailable";
    else if (!nvs("U4SE")) result.skip = "U4SE disabled or unread";
    else if (nvs("CMSK") != 1) result.skip = "requires TDM0 alone";
    else if (!holds[0].acquire(*io.nhi)) result.skip = "TDM0 power hold unavailable";
    else if (!holds[1].acquire(*io.port[0])) result.skip = "TRP0 power hold unavailable";
    else if (!holds[2].acquire(*io.port[1])) result.skip = "TRP1 power hold unavailable";
    else if (!controller || controller->evaluateInteger("WACT", &wake) != kIOReturnSuccess || wake != 0)
        result.skip = "firmware wake pending or unread";
    else result = negotiate(true, acpi);

    publishPhase(service, "query", result.query);
    publishPhase(service, "apply", result.apply);
    if (result.skip) service.setProperty("fwcm-skip", result.skip);
    if (result.cmosSaved) {
        service.setProperty("fwcm-cmos-previous", result.previous, 8);
        service.setProperty("fwcm-cmos-restore-attempted", result.restoreAttempted);
    }
    if (!result.apply.ran) return;
    service.setProperty("fwcm-stcm-request", 0ULL, 32);
    service.setProperty("fwcm-cmos-readback", result.readback, 8);
    service.setProperty("fwcm-cmos-restored", result.readback == result.previous);
    resources->setProperty("BigSurfFirmwareCmF4Readback", result.readback, 8);
    service.setProperty("fwcm-apply-start-ns", acpi.ns[0], 64);
    service.setProperty("fwcm-apply-end-ns", acpi.ns[1], 64);
    for (unsigned phase = 0; phase < 2; ++phase) {
        for (unsigned port = 0; port < 2; ++port) {
            const auto &s = acpi.samples[phase][port];
            char key[40];
            const char *when = phase ? "after" : "before";
            snprintf(key, sizeof(key), "fwcm-%s-trp%u-link", when, port);
            service.setProperty(key, s.link, 16);
            snprintf(key, sizeof(key), "fwcm-%s-trp%u-slot", when, port);
            service.setProperty(key, s.slot, 16);
            if (s.complete) {
                snprintf(key, sizeof(key), "fwcm-%s-trp%u-xdr-bridges", when, port);
                service.setProperty(key, s.bridges, 32);
            }
        }
    }
}

}}  // namespace bstb::fwcm
