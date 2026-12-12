// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded HID-over-I2C framing, ported from the pinned VoodooI2CHID transport.
#pragma once
#include "../I2C/Qualification/HIDProtocol.hpp"
#include <stddef.h>
namespace BigSurfI2CHID {
// Linux hid-core's HID_MAX_BUFFER_SIZE, the upper bound of any report. The Elan
// 04f3:4374's largest report is 7488 bytes (input 0x36); the old 4096 cap refused
// every IOHIDDevice element update before any I2C traffic (run Z8).
constexpr size_t maxReport = 16384;
inline void put16(uint8_t *p, uint16_t n) { p[0]=uint8_t(n);p[1]=uint8_t(n>>8); }
// Data bits of each (IOHIDReportType 0 input / 1 output / 2 feature, report ID),
// built once from the report descriptor; 0 = not in the descriptor. Kept in the
// table, not on the stack: the kext's frame limit is 4096 bytes.
struct ReportLengths { uint32_t bits[3][256]; };
inline bool reportLengths(const uint8_t *d,size_t n,ReportLengths &out) {
    for(auto &type:out.bits)for(auto &b:type)b=0;
    if(!d||!n)return false;
    struct Globals{uint32_t size,count,id;} g{0,0,0},stack[8];unsigned depth=0;
    auto fail=[&]{for(auto &type:out.bits)for(auto &b:type)b=0;return false;};
    for(size_t i=0;i<n;) {
        const uint8_t prefix=d[i];
        if(prefix==0xfe){if(i+1>=n)return fail();i+=3+size_t(d[i+1]);continue;} // long item: no report data
        const size_t len=(prefix&3)==3?4:(prefix&3);
        if(i+1+len>n)return fail();
        uint32_t v=0;for(size_t k=0;k<len;++k)v|=uint32_t(d[i+1+k])<<(8*k);
        i+=1+len;
        switch(prefix&0xfc) {
        case 0x74:g.size=v;break;
        case 0x94:g.count=v;break;
        case 0x84:if(!v||v>255)return fail();g.id=v;break;
        case 0xa4:if(depth==8)return fail();stack[depth++]=g;break;
        case 0xb4:if(!depth)return fail();g=stack[--depth];break;
        case 0x80:case 0x90:case 0xb0: {
            const unsigned t=(prefix&0xfc)==0x80?0:(prefix&0xfc)==0x90?1:2;
            const uint64_t total=uint64_t(out.bits[t][g.id])+uint64_t(g.size)*g.count;
            if(total>8*uint64_t(maxReport))return fail(); // Linux hid-core refuses such a descriptor
            out.bits[t][g.id]=uint32_t(total);break;
        }
        default:break;
        }
    }
    return true;
}
// Linux hid_report_len: data bytes rounded up, plus the ID byte of a numbered report.
inline size_t reportLength(const ReportLengths &t,unsigned type,uint8_t id) {
    if(type>=3||!t.bits[type][id])return 0;
    return (t.bits[type][id]+7)/8+(id?1:0);
}
// GET_REPORT payload bytes to request (the wire read is this + 2). Linux hid-core
// asks i2c_hid_get_report for the requested report's length, not the device's
// largest: IOHIDDevice::runElementValues passes the largest report (7488 bytes on
// the Elan) for every update. A report not in the table falls back to the caller's
// buffer; 0 when that exceeds maxReport.
inline size_t requestLength(const ReportLengths &t,unsigned type,uint8_t id,size_t caller) {
    const size_t known=reportLength(t,type,id);
    const size_t n=known&&known<caller?known:caller;
    return n<=maxReport?n:0;
}
// Return complete wire length including extended report ID, never truncate it.
inline size_t getCommand(uint8_t (&out)[7], uint16_t command, uint16_t data,
                         uint8_t id, uint8_t type) {
    if(type!=1 && type!=3)return 0;
    size_t n=4;put16(out,command);out[2]=uint8_t((type<<4)|(id<15?id:15));out[3]=2;
    if(id>=15)out[n++]=id;
    put16(out+n,data);return n+2;
}
inline size_t setCommand(uint8_t *out,size_t capacity,uint16_t command,uint16_t data,
                         uint8_t id,uint8_t type,const uint8_t *report,size_t size) {
    if(!out||!report||!size||size>maxReport||(type!=2&&type!=3))return 0;
    // IOHID numbered reports include their ID; unnumbered payloads do not.
    if(id && report[0]!=id)return 0;
    size_t n=4, total=4+(id>=15?1:0)+2+2+size;
    if(total>capacity)return 0;
    put16(out,command);out[2]=uint8_t((type<<4)|(id<15?id:15));out[3]=3;
    if(id>=15)out[n++]=id;
    put16(out+n,data);n+=2;put16(out+n,uint16_t(size+2));n+=2;
    for(size_t i=0;i<size;i++)out[n++]=report[i];
    return n;
}
enum class Packet { Invalid, Reset, Empty, Input };
inline Packet input(const uint8_t *p,size_t capacity,size_t &payload,bool bogusIrq) {
    if(!p||capacity<2||capacity>maxReport)return Packet::Invalid;
    size_t length=BigSurfHID::word(p);
    if(!length){payload=0;return Packet::Reset;}
    // Linux drivers/hid/i2c-hid/i2c-hid-core.c:i2c_hid_get_input
    // accepts the two-byte header without payload (a zero-size report that
    // hid-core drops), and ignores 0xffff only under I2C_HID_QUIRK_BOGUS_IRQ
    // (USB_VENDOR_ID_ELAN, any product). Neither is a RESET (zero).
    if(length==2||(bogusIrq&&length==0xffff)){payload=0;return Packet::Empty;}
    if(length<2||length>capacity)return Packet::Invalid;
    payload=length-2;return Packet::Input;
}
// GET_REPORT response: returns the payload length to copy, 0 for an empty or
// malformed response. Linux drivers/hid/i2c-hid/i2c-hid-core.c:i2c_hid_get_report
// reads recv_len+2 bytes, takes the device's length word (which counts itself),
// treats <= 2 as an empty report and copies min(recv_len, length-2). The caller's
// buffer is usually longer than the report: IOHIDDevice::runElementValues passes
// the largest report size of the device (Elan 04f3:4374: 7488-byte input 0x36)
// for every GET_REPORT, while feature 0x0a (Contact Count Maximum) answers 4.
inline size_t response(const uint8_t *p,size_t capacity,size_t expected) {
    if(!p||!expected||expected>maxReport||capacity!=expected+2)return 0;
    size_t length=BigSurfHID::word(p);
    if(length<=2)return 0;
    return length-2<expected?length-2:expected;
}
}
