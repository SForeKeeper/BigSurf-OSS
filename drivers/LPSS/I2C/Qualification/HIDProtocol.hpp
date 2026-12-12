// SPDX-License-Identifier: BSD-3-Clause
#ifndef BIGSURF_HID_PROTOCOL_HPP
#define BIGSURF_HID_PROTOCOL_HPP
#include <stdint.h>
namespace BigSurfHID {
constexpr unsigned descriptorSize = 30;
inline uint16_t word(const uint8_t* p) { return uint16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8); }
// HID-over-I2C 1.0 fixed descriptor. Bound all future device-controlled reads.
inline bool valid(const uint8_t* d, unsigned size) {
    return size == descriptorSize && word(d) == descriptorSize && word(d+2) == 0x100 &&
        word(d+4) > 0 && word(d+4) <= 4096 && word(d+6) != 0 &&
        word(d+8) != 0 && word(d+10) >= 2 && word(d+10) <= 4096 &&
        word(d+14) <= 4096 && (!word(d+14) || word(d+12)) &&
        word(d+16) != 0 && word(d+18) != 0 &&
        word(d+20) != 0 && word(d+20) != 0xffff &&
        word(d+22) != 0 && word(d+22) != 0xffff;
    // Reserved bytes 26..29 are not checked: Linux i2c_hid_fetch_hid_descriptor
    // checks only bcdVersion and wHIDDescLength.
}
template <typename Transport>
inline auto fetchDescriptor(Transport& transport, uint16_t reg, uint8_t* descriptor)
    -> decltype(transport.writeReadI2C(descriptor,2,descriptor,descriptorSize)) {
    uint8_t address[2]={uint8_t(reg),uint8_t(reg>>8)};
    return transport.writeReadI2C(address,2,descriptor,descriptorSize);
}
inline bool knownIdentity(const uint8_t* d, bool newer) {
    return word(d+20)==0x04f3 && word(d+22)==(newer ? 0x4375 : 0x4374);
}
inline void command(uint8_t* out, uint16_t reg, uint8_t opcode, uint8_t argument=0) {
    out[0]=reg & 255; out[1]=reg >> 8; out[2]=argument; out[3]=opcode;
}
}
#endif
