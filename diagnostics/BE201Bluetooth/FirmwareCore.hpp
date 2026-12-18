// SPDX-License-Identifier: GPL-2.0-or-later
// Intel SFI/TLV conventions from pinned Linux btintel.c/.h; see README.md.
#pragma once
#include "ProbeCore.hpp"
namespace be201bt {
inline uint16_t le16(const uint8_t *p) { return uint16_t(uint16_t(p[0])|(uint16_t(p[1])<<8)); }
inline uint32_t le32(const uint8_t *p) { return uint32_t(le16(p))|(uint32_t(le16(p+2))<<16); }
inline uint16_t packedTop(uint32_t top) {
    const uint16_t value=uint16_t(((top&0xfff)<<4)|((top>>24)&15));
    return uint16_t((value>>8)|(value<<8));
}
struct Version {
    uint32_t cnviTop=0, cnvrTop=0, cnviBT=0;
    uint8_t image=0, engine=0xff, limited=0xff;
    char firmwareID[9] {};
};
inline bool parseVersion(const uint8_t *event,size_t size,Version &version) {
    if (!readVersionComplete(event,size)) return false;
    Version result {}; unsigned present=0;
    for (size_t offset=6;offset<size;) {
        const uint8_t type=event[offset], length=event[offset+1];
        const uint8_t *value=event+offset+2;
        switch (type) {
            case 0x10: if (length!=4 || (present&1)) return false; result.cnviTop=le32(value); present|=1; break;
            case 0x11: if (length!=4 || (present&2)) return false; result.cnvrTop=le32(value); present|=2; break;
            case 0x12: result.cnviBT=le32(value); present|=4; break;
            case 0x1c: if (length!=1 || (present&8)) return false; result.image=value[0]; present|=8; break;
            case 0x2e: if (length!=1 || (present&16)) return false; result.limited=value[0]; present|=16; break;
            case 0x2f: if (length!=1 || (present&32)) return false; result.engine=value[0]; present|=32; break;
            case 0x50:
                if (length>8 || (present&64)) return false;
                for (unsigned i=0;i<length;++i) result.firmwareID[i]=char(value[i]);
                present|=64; break;
            default: break;
        }
        offset+=2+length;
    }
    if ((present&15)!=15) return false;
    version=result; return true;
}
// Validate the entire SFI command stream before the first device write. Only
// dual RSA/ECDSA images used by this known BlazarI firmware family are accepted.
inline size_t payloadFragment(const uint8_t *data,size_t remaining) {
    if (!data) return 0;
    size_t length=0;
    do {
        if (remaining-length<3) return 0;
        const size_t command=3+data[length+2];
        if (command>remaining-length) return 0;
        length+=command;
    } while (length&3);
    return length;
}
inline bool sfi(const uint8_t *data,size_t size,uint32_t &bootAddress) {
    if (!data || size<967 || size>2*1024*1024 || data[0]!=6 ||
        le32(data+8)!=0x10000 || data[644]!=6 || le32(data+652)!=0x20000) return false;
    bool bootFound=false; size_t fragment=0;
    for (size_t offset=964;offset<size;) {
        if (size-offset<3) return false;
        const size_t length=3+data[offset+2];
        if (length>size-offset) return false;
        if (le16(data+offset)==0xfc0e) {
            if (length<10 || bootFound) return false;
            bootAddress=le32(data+offset+3); bootFound=true;
        }
        offset+=length; fragment+=length;
        if (!(fragment&3)) fragment=0;
    }
    return bootFound && fragment==0;
}
inline bool ddc(const uint8_t *data,size_t size) {
    if (!data || !size || size>65536) return false;
    for (size_t offset=0;offset<size;) {
        const size_t length=size_t(data[offset])+1;
        if (length<3 || length>255 || length>size-offset) return false;
        offset+=length;
    }
    return true;
}
}
