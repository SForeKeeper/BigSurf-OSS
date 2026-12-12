// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace BigSurfButtons {
struct Resource {
    uint16_t pin = 0;
    char source[64] = {};
};

inline uint16_t word(const uint8_t *p) { return uint16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8); }

// MSHW0040 ACPI resource parser.
// References:
// - refs/linux/drivers/input/misc/soc_button_array.c: soc_button_MSHW0040 (indices 0, 2, 4)
// - refs/linux-surface/patches/6.12/0008-surface-button.patch
// Takes GpioInt indices 0, 2, 4 (soc_button_MSHW0040) and handles trailing buffer
// padding after EndTag (0x79). Interrupt flags are ignored: like gpio_keys, the
// buttons are read as GPIO lines with edge-both interrupts.
inline bool resources(const uint8_t *bytes, size_t size, Resource (&out)[3]) {
    if (!bytes || size < 2) return false;
    Resource gpios[16]{};
    unsigned count = 0;
    size_t offset = 0;
    bool endTagSeen = false;

    while (offset < size) {
        uint8_t tag = bytes[offset];
        if (tag == 0x79) { // EndTag (Small Item 0x0F, length 1: tag + checksum byte)
            if (size - offset < 2) return false;
            endTagSeen = true;
            break;
        }
        if (tag == 0x8c) { // GpioConnection (Large Item 0x0C)
            if (size - offset < 3) return false;
            size_t length = word(bytes + offset + 1);
            size_t total = 3 + length;
            if (length < 22 || offset + total > size) return false;
            const uint8_t *p = bytes + offset;
            if (p[3] != 1) return false; // ACPI GPIO revision 1
            uint16_t pinOffset = word(p + 14);
            uint16_t sourceOffset = word(p + 17);
            if (pinOffset < 23 || pinOffset + 2 > total ||
                sourceOffset < pinOffset + 2 || sourceOffset >= total) return false;

            size_t n = 0;
            while (sourceOffset + n < total && p[sourceOffset + n] != 0) {
                if (n >= sizeof(Resource::source) - 1) return false;
                ++n;
            }
            if (sourceOffset + n >= total || p[sourceOffset + n] != 0 || n == 0) return false;

            if (count < 16) {
                Resource &r = gpios[count];
                r.pin = word(p + pinOffset);
                memcpy(r.source, p + sourceOffset, n);
                r.source[n] = '\0';
                ++count;
            }
            offset += total;
        } else if ((tag & 0x80) == 0) { // Other small item
            size_t length = tag & 7;
            if (offset + 1 + length > size) return false;
            offset += 1 + length;
        } else { // Other large item
            if (size - offset < 3) return false;
            size_t length = word(bytes + offset + 1);
            if (offset + 3 + length > size) return false;
            offset += 3 + length;
        }
    }

    if (!endTagSeen) return false;

    if (count >= 6) {
        // Paired layout: verify matching pins in pairs if both GpioInt and GpioIo present
        for (unsigned i = 0; i < 3; ++i) {
            if (gpios[2 * i].pin != gpios[2 * i + 1].pin) return false;
            if (strcmp(gpios[2 * i].source, gpios[2 * i + 1].source) != 0) return false;
            out[i] = gpios[2 * i];
        }
        return true;
    } else if (count >= 5) {
        out[0] = gpios[0];
        out[1] = gpios[2];
        out[2] = gpios[4];
        return true;
    }
    return false;
}

struct Debounce {
    bool pending=false, raw=false, stable=false;
    uint64_t deadline=0;
    void observe(bool pressed,uint64_t now) {
        // Like gpio_keys' edge-triggered debounce, only a changed raw input
        // starts a new interval; settled backstop samples stay idle.
        if(pressed!=raw){raw=pressed;deadline=now+50;pending=true;}
    }
    bool settle(uint64_t now,bool &pressed) {
        if(!pending||now<deadline)return false;
        pending=false;if(stable==raw)return false;
        stable=raw;pressed=stable;return true;
    }
    void clear(){pending=false;raw=false;stable=false;deadline=0;}
};

// Consume a sleep/wake press through its debounced release, then let the
// next press take the user's usual power-key action.
struct WakePress {
    bool suppressing = false;
    Debounce release;

    void begin() {
        suppressing = true;
        release.clear();
        release.raw = release.stable = true;
    }

    void observe(bool pressed, uint64_t now) {
        if (!suppressing) return;
        release.observe(pressed, now);
        bool held;
        if (release.settle(now, held) && !held) suppressing = false;
    }

    uint8_t filter(uint8_t buttons) const {
        return suppressing ? uint8_t(buttons & ~1u) : buttons;
    }
};
}
