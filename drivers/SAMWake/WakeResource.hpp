#ifndef BIGSURF_SAM_WAKE_RESOURCE_HPP
#define BIGSURF_SAM_WAKE_RESOURCE_HPP
#include <stdint.h>
#include <stddef.h>
namespace BigSurfSAMWake {
// SSDT16/SsdtSurf saved on the target: interrupt (not following GPIO IO),
// pin 40, \\_SB.GPI5, edge/active-high/shared/wake flags 0x19. Fail closed
// when firmware changes this exact contract rather than guessing a new pin.
static const uint8_t WakeDescriptor[] = {
    0x8c,0x20,0x00,0x01,0x00,0x01,0x00,0x19,0x00,0x03,0x00,0x00,
    0x00,0x00,0x17,0x00,0x00,0x19,0x00,0x23,0x00,0x00,0x00,0x28,
    0x00,0x5c,0x5f,0x53,0x42,0x2e,0x47,0x50,0x49,0x35,0x00
};
static inline bool exactWakeResource(const uint8_t *bytes, size_t length) {
    if (!bytes) return false;
    unsigned matches = 0;
    for (size_t offset = 0; offset < length;) {
        uint8_t tag = bytes[offset];
        size_t size;
        if (tag & 0x80) {
            if (length - offset < 3) return false;
            size = 3 + bytes[offset + 1] + (size_t(bytes[offset + 2]) << 8);
        } else {
            size = 1 + (tag & 7);
            if ((tag >> 3) == 0x0f) return size == 2 && offset + size == length && matches == 1;
        }
        if (size > length - offset) return false;
        if (tag == 0x8c && size >= 5 && bytes[offset + 4] == 0) {
            if (size != sizeof(WakeDescriptor)) return false;
            for (size_t index = 0; index < size; ++index)
                if (bytes[offset + index] != WakeDescriptor[index]) return false;
            if (++matches != 1) return false;
        }
        offset += size;
    }
    return false; // Resource templates must have an EndTag.
}
}
#endif
