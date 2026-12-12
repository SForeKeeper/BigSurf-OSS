// Platform-wide USB4 ownership. Check the caller's live-consumer policy
// before each side effect: Surface U4FN updates OSU4 even on a query.
#pragma once
#include <stdint.h>
namespace bstb { namespace native {
constexpr uint32_t NativeUsb4 = 0x40000, Usb3 = 1, Dp = 2, Pcie = 4;
// intel_pmc_mux's pmc_usb_mux_safe_state identifies safe mode separately from
// a USB4 link. USB2 can stay active on xHCI while the high-speed mux is safe.
// A connected port with HPD status, a TBT HPD source or an unknown mode stays protected.
inline bool idlePort(uint32_t status) {
    if (status == ~0U) return false;
    if (!(status >> 31)) return true;
    constexpr unsigned usb = 3, safeMode = 4, altModeUsb = 0xc;
    const unsigned mode = (status >> 6) & 15;
    return !(status & 0x7000U) && (mode == usb || mode == safeMode || mode == altModeUsb);
}

struct OscReply {
    bool valid {};
    uint32_t data[3] {};
};
struct Osc {
    OscReply platformQuery {}, platformCommit {}, usbQuery {}, usbCommit {};
    uint32_t previous {}, platform {}, protocols {};
    const char *state = "pending";

    // Linux acpi_osc_handshake intersects query output before committing it.
    // A masked native bit would select firmware mode in DOCM if committed.
    template<class Acpi, class Eligible> bool negotiate(Acpi &acpi, Eligible eligible, bool requestUsb3 = false) {
        if (!eligible()) { state = "protected boot path"; return false; }
        if (!platformQuery.valid && !acpi.support(previous)) { state = "OSCP unread"; return false; }
        uint32_t requested = previous | NativeUsb4;
        platformQuery = acpi.call(false, true, requested);
        if (!acceptedQuery(platformQuery) || !(platformQuery.data[1] & NativeUsb4)) {
            state = "platform query refused"; return false;
        }
        requested &= platformQuery.data[1];
        // DOCM may switch both routers during this commit. Query AML can sleep.
        if (!eligible()) { state = "consumer appeared during query"; return false; }
        platformCommit = acpi.call(false, false, requested);
        platform = requested & platformCommit.data[1];
        if (!committed(platformCommit, requested, platform)) {
            state = "platform commit refused"; return false;
        }
        const unsigned wanted = Dp | Pcie | (requestUsb3 ? Usb3 : 0U);
        usbQuery = acpi.call(true, true, wanted);
        requested = usbQuery.data[2] & wanted;
        if (!acceptedQuery(usbQuery) || !requested) {
            state = "USB4 query refused"; return false;
        }
        usbCommit = acpi.call(true, false, requested);
        protocols = requested & usbCommit.data[2];
        // An optional USB3 grant can disappear between query and commit.
        // Keep the native channel if the commit still grants DP/PCIe exactly.
        if (!protocols || !committed(usbCommit, requested & ~Usb3, protocols & ~Usb3)) {
            state = "USB4 commit refused"; return false;
        }
        state = "granted";
        return true;
    }
    static bool committed(const OscReply &reply, uint32_t requested, uint32_t granted) {
        // acpi_osc_handshake tolerates a capabilities-mask status on commit
        // when firmware echoes every intersected bit (Surface USB4 EPTU=0).
        return reply.valid && !(reply.data[0] & ~0x10U) && granted == requested;
    }
    static bool acceptedQuery(const OscReply &reply) {
        // ACPI _OSC status bit 0 echoes Query, bit 4 reports masked bits.
        return reply.valid && !(reply.data[0] & ~0x11U);
    }
};
}} // namespace bstb::native
