#ifndef BIGSURF_SAM_RESOURCES_HPP
#define BIGSURF_SAM_RESOURCES_HPP
#include "SamFraming.hpp"
namespace BigSurfSAM {
struct UARTResource {
    uint32_t baudrate {0};
    uint8_t dataBits {0}, stopBits {0}, parity {0};
    bool flowControl {false};
};
// Candidate deliberately accepts only the recorded UART resource source.
// GPIO descriptors remain firmware-owned until a Lunar Lake backend exists.
static inline bool uartResource(const uint8_t *bytes, size_t length, UARTResource &out) {
    if (!bytes) return false;
    static const char source[] = "\\_SB.PC00.UA00";
    bool found = false;
    size_t offset = 0;
    while (offset < length) {
        uint8_t tag = bytes[offset];
        if (!(tag & 0x80)) {
            size_t size = 1 + (tag & 7);
            if (size > length - offset) return false;
            if ((tag >> 3) == 0xf) return found && size == 2 && offset + size == length;
            offset += size;
            continue;
        }
        if (length - offset < 3) return false;
        size_t size = 3 + read16(bytes + offset + 1);
        if (size > length - offset) return false;
        const uint8_t *resource = bytes + offset;
        if (tag == 0x8e) {
            if (size < 12) return false;
            if (resource[5] == 3) {
                if (found || size < 22 || read16(resource + 10) != 10 ||
                    size != 22 + sizeof(source)) return false;
                for (size_t i = 0; i < sizeof(source); ++i)
                    if (resource[22 + i] != static_cast<uint8_t>(source[i])) return false;
                uint16_t flags = read16(resource + 7);
                out.baudrate = static_cast<uint32_t>(resource[12]) |
                    (static_cast<uint32_t>(resource[13]) << 8) |
                    (static_cast<uint32_t>(resource[14]) << 16) |
                    (static_cast<uint32_t>(resource[15]) << 24);
                out.dataBits = (flags >> 4) & 7;
                out.stopBits = (flags >> 2) & 3;
                out.parity = resource[20];
                out.flowControl = (flags & 3) == 1;
                if (!out.baudrate || out.dataBits != 3 || out.stopBits != 1 ||
                    out.parity || (flags & 0x80) || (flags & 3) != 1) return false;
                found = true;
            }
        }
        offset += size;
    }
    return false; // EndTag is required.
}
}
#endif
