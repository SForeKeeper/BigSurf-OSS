// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace SurfacePowerWake {
// SsdtSurf MSHW0040's first GpioInt, separate from the SAM event line.
constexpr char source[] = "\\_SB.GPI5";
constexpr int pin = 28;
constexpr int fallingEdge = 2;
constexpr uint8_t gsi = 14;

inline bool matches(const char *controller, int localPin) {
    return localPin == pin && !strcmp(controller, source);
}

inline bool parentInterrupt(const char *controller, const void *specifier, size_t length) {
    // The Surface IOACPI specifier is two little-endian words: GSI 14,
    // and flags 7 (level-triggered, valid, active-low).
    constexpr uint8_t expected[] = {gsi, 0, 0, 0, 7, 0, 0, 0};
    return !strcmp(controller, "io-apic-0") && length == sizeof(expected) &&
        !memcmp(specifier, expected, sizeof(expected));
}
}
