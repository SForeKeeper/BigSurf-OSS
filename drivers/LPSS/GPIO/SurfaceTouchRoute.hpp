// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <string.h>

// Deliberately a single, observed Surface route, not a GSI-to-GPIO discovery API.
// PADCFG1's low byte is checked against this known tuple, not interpreted as a
// globally unique GSI mapping on arbitrary Intel communities.
namespace SurfaceTouchRoute {
constexpr unsigned pin = 44;
constexpr uint32_t gsi = 108;
constexpr const char *source = "\\_SB.GPI1";
inline bool device(const char *node, const char *hid) {
    return node && hid && !strcmp(node,"TPL1") && !strcmp(hid,"MSHW0584");
}
inline bool apic(const char *node, const char *hid, const char *controller,
                 uint32_t interrupt, uint32_t flags) {
    // The observed IOACPI specifier uses bit0 for level and bit1 for type-valid.
    return device(node,hid) && controller && !strcmp(controller,"io-apic-0") &&
        interrupt==gsi && flags==3;
}
inline bool matches(const char *node, const char *hid, const char *controller,
                    unsigned localPin, uint32_t interrupt) {
    return device(node,hid) && controller && !strcmp(controller,source) &&
        localPin==pin && interrupt==gsi;
}
inline bool interruptFlags(uint32_t flags) {
    // AML ExtendedInterrupt flags, NOT IOInterruptSpecifiers: consumer bit0,
    // edge bit1, active-low bit2, shared bit3, wake bit4.
    return (flags&7u)==5u && !(flags&~31u);
}
inline bool interruptResource(const uint8_t *bytes,size_t length,uint32_t &flags) {
    if(!bytes||!length||length>4096)return false;
    bool found=false;
    for(size_t offset=0;offset<length;) {
        const uint8_t tag=bytes[offset];
        if(!(tag&0x80)) {
            const size_t size=1+(tag&7);
            if(size>length-offset)return false;
            if((tag>>3)==15)return tag==0x79&&found;
            offset+=size;continue;
        }
        if(length-offset<3)return false;
        const size_t payload=size_t(bytes[offset+1])|(size_t(bytes[offset+2])<<8);
        if(payload>length-offset-3)return false;
        if(tag==0x89) {
            // This platform has one unambiguous, single-entry interrupt resource.
            if(found||payload<6||bytes[offset+4]!=1)return false;
            const uint8_t *p=bytes+offset+5;
            const uint32_t irq=uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;
            if(irq!=gsi||!interruptFlags(bytes[offset+3]))return false;
            flags=bytes[offset+3];found=true;
        }
        offset+=3+payload;
    }
    return false; // Missing EndTag, truncated or missing interrupt metadata.
}
inline bool decode(uint32_t cfg0, uint32_t cfg1, bool level, unsigned &type) {
    // Qualified original: level direct input with RXINV0. The removed IOAPIC
    // route applies active-low from the independently validated _CRS resource.
    // Fold that inversion into GPIO RXINV; preserving RXINV0 caused an idle
    // interrupt/reset storm on kit032 (original raw PADCFG0=0x80100102).
    if (!level || !(cfg0&(1u<<20)) ||
        (cfg0&((15u<<10)|(7u<<17)|(1u<<9)|(1u<<23)|(3u<<25))) ||
        !(cfg0&(1u<<8)) || (cfg1&0xff)!=gsi) return false;
    type=8;
    return true;
}
}
