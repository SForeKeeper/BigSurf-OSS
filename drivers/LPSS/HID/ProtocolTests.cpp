#include "I2CHIDProtocol.hpp"
#include "SyntheticDigitizer.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <initializer_list>
using namespace BigSurfI2CHID;
int main() {
    uint8_t get[7]{};
    const uint8_t ordinary[]={0x34,0x12,0x32,2,0x78,0x56};
    assert(getCommand(get,0x1234,0x5678,2,3)==6 && !memcmp(get,ordinary,6));
    const uint8_t extended[]={0x34,0x12,0x3f,2,0x81,0x78,0x56};
    assert(getCommand(get,0x1234,0x5678,0x81,3)==7 && !memcmp(get,extended,7));
    assert(!getCommand(get,0,0,0,2));
    uint8_t out[4120]{};
    uint8_t report[]={0x81,0x12,0x34};
    const uint8_t expected[]={0x34,0x12,0x3f,3,0x81,0x78,0x56,5,0,0x81,0x12,0x34};
    assert(setCommand(out,sizeof(out),0x1234,0x5678,0x81,3,report,3)==12);
    assert(!memcmp(out,expected,12));
    // Extended ID remains 0x81 in payload, not the escape nibble 0x0f.
    uint8_t large[300]{};large[0]=0x81;
    assert(setCommand(out,sizeof(out),0x1234,0x5678,0x81,3,large,300)==309);
    assert(out[7]==0x2e && out[8]==1 && out[9]==0x81);
    out[0]=0xaa;
    assert(!setCommand(out,11,0,0,0x81,3,report,3)&&out[0]==0xaa);
    assert(!setCommand(out,sizeof(out),0,0,2,3,report,3));
    assert(!setCommand(out,sizeof(out),0,0,0,3,report,0));
    assert(!setCommand(out,sizeof(out),0,0,0,3,report,maxReport+1));
    assert(!setCommand(out,sizeof(out),0,0,0,1,report,3));
    uint8_t unnumbered[]={0x55,0x66};
    assert(setCommand(out,sizeof(out),0x1234,0x5678,0,2,unnumbered,2)==10);
    assert(out[2]==0x20 && out[6]==4 && out[8]==0x55 && out[9]==0x66);
    size_t payload=99;uint8_t inputBytes[]={5,0,1,2,3,99};
    assert(input(inputBytes,6,payload,true)==Packet::Input&&payload==3);
    for(uint8_t length: {uint8_t(1),uint8_t(7)}) {
        inputBytes[0]=length;payload=99;
        assert(input(inputBytes,6,payload,true)==Packet::Invalid&&payload==99);
    }
    inputBytes[0]=2;payload=99;
    assert(input(inputBytes,6,payload,true)==Packet::Empty&&payload==0);
    assert(input(inputBytes,2,payload,true)==Packet::Empty&&payload==0);
    // Elan I2C_HID_QUIRK_BOGUS_IRQ: 0xffff length is ignored as an empty packet.
    inputBytes[0]=0xff;inputBytes[1]=0xff;payload=99;
    assert(input(inputBytes,6,payload,true)==Packet::Empty&&payload==0);
    assert(input(inputBytes,6,payload,false)==Packet::Invalid); // quirk is Elan-only
    inputBytes[1]=0;
    inputBytes[0]=0;assert(input(inputBytes,6,payload,true)==Packet::Reset&&payload==0);
    assert(input(nullptr,6,payload,true)==Packet::Invalid);
    assert(input(inputBytes,1,payload,true)==Packet::Invalid);
    inputBytes[0]=5;assert(response(inputBytes,5,3)==3);
    assert(response(inputBytes,6,4)==3);                 // shorter than the buffer
    assert(!response(inputBytes,4,3)&&!response(nullptr,5,3)); // capacity must be expected+2
    // Run Z7: Contact Count Maximum (feature 0x0a, ID + 1 byte) read into
    // IOHIDDevice's 257-byte buffer (largest report, feature 0x44) must copy 2.
    uint8_t contact[259]{4,0,0x0a,10};
    assert(response(contact,259,257)==2);
    contact[0]=2;assert(!response(contact,259,257));     // empty report
    contact[0]=1;assert(!response(contact,259,257));
    contact[0]=0xff;contact[1]=0xff;assert(response(contact,259,257)==257); // clipped like Linux
    contact[0]=0x03;contact[1]=0x01;assert(response(contact,259,257)==257); // 259 = full buffer
    // Run Z8: the same read with the buffer IOHIDDevice really passes, the device's
    // largest report (7488 bytes, Elan input 0x36), within the Linux bound.
    static uint8_t largest[7490]{4,0,0x0a,10};
    assert(7488<=maxReport&&response(largest,7490,7488)==2);
    largest[0]=0x42;largest[1]=0x1d;assert(response(largest,7490,7488)==7488);
    assert(!response(largest,maxReport+3,maxReport+1));  // past HID_MAX_BUFFER_SIZE
    static uint8_t wire[maxReport+16],big[maxReport+1]{0x0a};
    assert(setCommand(wire,sizeof(wire),0x05,0x06,0x0a,3,big,maxReport));
    assert(!setCommand(wire,sizeof(wire),0x05,0x06,0x0a,3,big,maxReport+1));
    // Report table from the synthetic Elan-layout descriptor, and GET_REPORT sizing: read the
    // requested report's length (Linux hid_report_len), not IOHIDDevice's buffer.
    static ReportLengths table;
    assert(reportLengths(syntheticDigitizer,sizeof(syntheticDigitizer),table));
    assert(reportLength(table,2,0x0a)==2&&reportLength(table,0,0x36)==7488&&reportLength(table,1,0x03)==33);
    assert(reportLength(table,2,0x2d)==511&&reportLength(table,0,0x01)==61&&!reportLength(table,2,0x99)&&!reportLength(table,0,0x0a+0x80));
    assert(!reportLength(table,3,0x0a));
    assert(requestLength(table,2,0x0a,7488)==2);          // Contact Count Maximum: 4 bytes on the wire
    assert(requestLength(table,0,0x36,7488)==7488);       // input 0x36 is the largest report: 7490 on the wire
    assert(requestLength(table,2,0x0a,1)==1);             // a shorter caller buffer bounds the read, as Linux min()
    assert(requestLength(table,2,0x99,300)==300);         // not in the table: the caller's size
    assert(!requestLength(table,2,0x99,maxReport+1)&&requestLength(table,2,0x0a,maxReport+1)==2);
    uint8_t reply[4]{4,0,0x0a,10};assert(response(reply,requestLength(table,2,0x0a,7488)+2,2)==2);
    // Unparsable descriptors leave the table empty, so every read uses the caller's size.
    const uint8_t pop[]={0xb4};assert(!reportLengths(pop,1,table)&&!reportLength(table,0,0x36));
    const uint8_t cut[]={0x75};assert(!reportLengths(cut,1,table)&&requestLength(table,2,0x0a,7488)==7488);
    const uint8_t huge[]={0x85,0x01,0x76,0x00,0x01,0x96,0x01,0x02,0x81,0x02};  // 256 x 513 bits > 16384 bytes
    assert(!reportLengths(huge,sizeof(huge),table));
    const uint8_t plain[]={0x75,0x08,0x95,0x03,0xb1,0x02,0x75,0x04,0x95,0x01,0xb1,0x03};
    assert(reportLengths(plain,sizeof(plain),table)&&reportLength(table,2,0)==4); // 28 bits, no ID byte
    puts("PASS: HID-over-I2C extended IDs, >255-byte reports, bounded commands, GET lengths shorter than the buffer (257 and 7488 bytes), per-report GET sizes from the synthetic descriptor, input/reset framing");
}
