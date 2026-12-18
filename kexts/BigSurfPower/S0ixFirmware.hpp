#pragma once
#include "S0ix.hpp"

namespace bsp { namespace s0ix {

constexpr uint32_t DeepIdleSleepType = 7;
constexpr uint16_t S0ixSleepParametersVersion = 2;
constexpr size_t SleepParametersLength = 64;

// IOPMPrivate.h, packed IOPMSystemSleepParameters v2.
inline bool finalDeepIdle(const uint8_t *bytes, size_t length, uint32_t earlyType, bool fresh) {
    return fresh && earlyType == DeepIdleSleepType && bytes && length == SleepParametersLength &&
           bytes[0] == S0ixSleepParametersVersion && bytes[1] == 0 &&
           firmware::u32(bytes + 4) == DeepIdleSleepType;
}

constexpr unsigned SciGsi = 9, ButtonGsi = 14;

inline bool surfaceButtonSpecifier(const uint8_t *bytes, size_t length) {
    return bytes && length == 8 && firmware::u32(bytes) == ButtonGsi && firmware::u32(bytes + 4) == 7;
}

enum class DsmVendor : unsigned { Intel, Microsoft };

struct DsmMasks {
    uint32_t intel, microsoft;
    bool advertises(DsmVendor vendor, unsigned function) const {
        return ((vendor == DsmVendor::Intel ? intel : microsoft) & (1U << function)) != 0;
    }
};

struct DsmPair { DsmVendor vendor; uint8_t enter, leave; };
constexpr DsmPair DsmPairs[] = {
    {DsmVendor::Intel, 3, 4}, {DsmVendor::Microsoft, 3, 4},
    {DsmVendor::Microsoft, 7, 8}, {DsmVendor::Microsoft, 5, 6}, {DsmVendor::Intel, 5, 6},
};
constexpr unsigned DsmPairCount = sizeof(DsmPairs) / sizeof(DsmPairs[0]);

inline bool canEnterPepd(DsmMasks masks) {
    bool any = false;
    for (auto pair : DsmPairs) {
        if (!masks.advertises(pair.vendor, pair.enter)) continue;
        if (!masks.advertises(pair.vendor, pair.leave)) return false;
        any = true;
    }
    return any;
}

// Store each attempted bit before invocation, as an AML error can follow a state change.
template <typename Invoke>
bool enterPepd(DsmMasks masks, uint32_t &attempted, Invoke &invoke) {
    attempted = 0;
    for (unsigned i = 0; i < DsmPairCount; ++i) {
        const auto pair = DsmPairs[i];
        if (!masks.advertises(pair.vendor, pair.enter)) continue;
        attempted |= 1U << i;
        if (!invoke(pair.vendor, pair.enter)) return false;
    }
    return true;
}

template <typename Invoke>
bool leavePepd(DsmMasks masks, uint32_t attempted, bool entered, Invoke &invoke) {
    bool ok = true;
    for (unsigned i = DsmPairCount; i > 0; --i) {
        const auto pair = DsmPairs[i - 1];
        // Linux sends display intent between Microsoft Exit and Modern Standby Exit.
        if (i == 3 && entered && masks.advertises(DsmVendor::Microsoft, 9))
            if (!invoke(DsmVendor::Microsoft, 9)) ok = false;
        if ((entered || (attempted & (1U << (i - 1)))) && masks.advertises(pair.vendor, pair.leave))
            if (!invoke(pair.vendor, pair.leave)) ok = false;
    }
    return ok;
}

// Display standby keeps the scheduler, UART and device drivers running. Runs Screen Off/On (Intel 3/4, Microsoft 3/4),
// Modern Standby Entry/Exit + Turn-On-Display (Microsoft 7/9/8), and the non-GUAM Intel LPS0 Entry/Exit pair (Intel
// 5/6 at DsmPairs[4]: LPCB.NTIR if present plus \_SB.PC00.DPOF in Linux acpi_s2idle_prepare_late_lps0 /
// acpi_s2idle_restore_early_lps0 order; Microsoft 5/6 and Intel's GUAM remain omitted).
struct DisplayPepd {
    uint32_t pending {};
    bool turnOnSupported {};

    // Called under standbyGate after every head slept. Keep the inverse of an attempted AML call even
    // on error: the method can have changed a GPIO or IOM register before returning the error.
    template<class Invoke> bool enter(DsmMasks supported, Invoke &invoke) {
        if (pending && !leave(invoke)) return false;
        constexpr uint32_t screen = (1U << 3) | (1U << 4);
        constexpr uint32_t intelLps0 = (1U << 5) | (1U << 6);
        const DsmMasks masks {supported.intel & (screen | intelLps0),
                              supported.microsoft & (screen | (1U << 7) | (1U << 8))};
        // Linux skips absent LPS0 callbacks. Keep the existing C10 interval usable on PMC-only
        // boots; the attempted mask distinguishes that case in the interval report.
        if (!(masks.intel & ((1U << 3) | (1U << 5))) && !(masks.microsoft & ((1U << 3) | (1U << 7)))) return true;
        turnOnSupported = supported.advertises(DsmVendor::Microsoft, 9);
        return canEnterPepd(masks) && enterPepd(masks, pending, invoke);
    }

    // After C10 drains, including on entry rollback. Restore every attempted pair in Linux reverse order.
    // A failed inverse remains due for the next recovery; successful ones need no further AML evaluation.
    template<class Invoke> bool leave(Invoke &invoke) {
        bool ok = true;
        for (unsigned i = DsmPairCount; i > 0; --i) {
            const uint32_t bit = 1U << (i - 1);
            if (!(pending & bit)) continue;
            const auto pair = DsmPairs[i - 1];
            // acpi_s2idle_restore_early_lps0 sends display-on intent before Modern Standby exit.
            // Retry that sequence as a pair, including after a partial AML entry.
            if (pair.vendor == DsmVendor::Microsoft && pair.leave == 8 &&
                turnOnSupported && !invoke(DsmVendor::Microsoft, 9)) {
                ok = false;
                continue;
            }
            if (invoke(pair.vendor, pair.leave)) pending &= ~bit;
            else ok = false;
        }
        return ok;
    }
};

} }
