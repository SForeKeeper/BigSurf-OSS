// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace be201bt {
constexpr uint16_t Vendor = 0x8086, Device = 0xa876;
constexpr size_t FunctionControl = 0x24, HardwareRevision = 0x28,
    RadioRevision = 0x9c, BootStage = 0x108, IPCStatus = 0x110,
    ImageResponse = 0x12c;
constexpr size_t RequiredBARLength = ImageResponse + sizeof(uint32_t);
inline bool validRegister(size_t length, size_t offset) {
    return !(offset & 3) && offset <= length && length - offset >= 4;
}
inline bool identity(uint16_t vendor, uint16_t device) {
    return vendor == Vendor && device == Device;
}
inline const char *bootImage(uint32_t value) {
    if (value == UINT32_MAX) return "inaccessible";
    if (value & ((1u << 10) | (1u << 11) | (1u << 13) | (1u << 14)))
        return "fault-or-lockdown";
    if (value&4) return "operational-firmware";
    if (value&2) return "intermediate-loader";
    if (value&1) return "rom";
    return "unknown";
}
inline bool expectedBoot(uint32_t stage,uint8_t image) {
    if (stage==UINT32_MAX || (stage&((1u<<10)|(1u<<11)|(1u<<13)|(1u<<14)))) return false;
    if (image==4) return (stage&4)!=0;
    if (image==2) return (stage&2) && !(stage&4);
    return image==1 && (stage&1) && !(stage&6);
}
// PCIe packet type occupies FOUR little-endian bytes, then the HCI header.
inline size_t readVersionCommand(uint8_t *out, size_t capacity) {
    if (capacity < 8) return 0;
    const uint8_t command[] = {1, 0, 0, 0, 5, 0xfc, 1, 0xff};
    for (size_t i = 0; i < sizeof(command); ++i) out[i] = command[i];
    return sizeof(command);
}
// HCI event without PCIe type header. Validate opcode, event length, and status
// before considering a vendor Read Version command complete.
inline bool readVersionComplete(const uint8_t *event, size_t size) {
    if (!event || size < 8 || event[0] != 0x0e ||
        size_t(event[1]) + 2 != size || event[1] < 6 ||
        event[3] != 5 || event[4] != 0xfc || event[5] != 0) return false;
    bool cnvi=false;
    for (size_t offset=6; offset<size;) {
        if (size-offset<2) return false;
        const uint8_t type=event[offset], length=event[offset+1];
        offset+=2;
        if (length>size-offset) return false;
        if (type==0x12) { if (length!=4 || cnvi) return false; cnvi=true; }
        offset+=length;
    }
    return cnvi;
}
}
