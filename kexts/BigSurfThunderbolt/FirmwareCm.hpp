// The Surface system-bus _OSC handshake performed at NHI start. The ACPI adapter
// evaluates each request synchronously and keeps the raw reply for the boot readout.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace bstb { namespace fwcm {

// ACPI ToUUID encodes the first three fields of 0811b06e-4a27-44f9-8d60-3cbbc22e7b48
// little-endian. This is the platform-wide UUID in acpi_bus_osc_negotiate_platform_control.
constexpr uint8_t PlatformUuid[] = {
    0x6e, 0xb0, 0x11, 0x08, 0x27, 0x4a, 0xf9, 0x44, 0x8d, 0x60, 0x3c, 0xbb, 0xc2, 0x2e, 0x7b, 0x48
};
constexpr uint32_t NativeUsb4 = 1U << 18;
constexpr uint32_t QueryEnable = 1;
constexpr uint32_t QueryErrors = 0x0e;  // acpi_osc_error_check tolerates capabilities masked (0x10) on query.

// Both the x86 NHI driver and its host tests use the ACPI little-endian wire layout.
struct Capabilities {
    uint32_t status;
    uint32_t support;
};
static_assert(sizeof(Capabilities) == 8, "platform _OSC takes two DWORDs");

struct Reply {
    bool ran = false;
    int32_t ioReturn = 0;
    bool decoded = false;
    Capabilities words {};

    // A successful ACPI evaluation can return a different type or size. As in
    // acpi_eval_osc, only a buffer of the requested length supplies the DWORDs.
    void decode(const void *bytes, size_t size) {
        if (!bytes || size != sizeof(words)) return;
        __builtin_memcpy(&words, bytes, sizeof(words));
        decoded = true;
    }
};

struct Handshake {
    Reply query;
    Reply apply;
    bool cmosSaved = false, restoreAttempted = false;
    uint8_t previous = 0, readback = 0;
    const char *skip = nullptr;
};

// Called before the driver's first NHI operation. U4SE comes from the Surface NVS
// field, with zero also covering an unread field. Each reply belongs to this call.
template <class Acpi>
Handshake negotiate(bool u4se, Acpi &acpi) {
    Handshake result {};
    if (!u4se) {
        // U4FN's disabled branch calls STCM(1) even on a query with native USB4 clear.
        result.skip = "U4SE disabled or unread";
        return result;
    }
    uint32_t support = 0;
    if (!acpi.readSupport(support)) {
        result.skip = "OSCP unread";
        return result;
    }

    // The DSDT stores the entire input in OSCP. Preserve any unrelated OS capabilities.
    support &= ~NativeUsb4;
    acpi.evaluate(PlatformUuid, 1, 2, {QueryEnable, support}, result.query);
    if (!result.query.decoded || (result.query.words.status & QueryErrors)) return result;

    // acpi_osc_handshake intersects the query result with the request. Linux stops
    // on an empty intersection, but U4FN reaches DOCM for firmware CM only on apply.
    support &= result.query.words.support;
    // DOCM writes F4 before STCM. An AML timeout or a malformed reply can follow
    // that write, so cleanup depends on entering the evaluator, not its reply.
    result.cmosSaved = acpi.saveRecord(result.previous);
    if (!result.cmosSaved) {
        result.skip = "extended CMOS unread";
        return result;
    }
    acpi.sample(true);
    acpi.evaluate(PlatformUuid, 1, 2, {0, support}, result.apply);
    if (result.apply.ran) {
        acpi.sample(false);
        result.readback = acpi.restoreRecord(result.previous);
        result.restoreAttempted = true;
    }
    return result;
}

}}  // namespace bstb::fwcm
