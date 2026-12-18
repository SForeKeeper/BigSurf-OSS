// SPDX-License-Identifier: BSD-3-Clause
#include "TouchDescriptor.hpp"
#include "Elan4374DescriptorFixture.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace BigSurfTouch;

static std::vector<uint8_t> captured() {
    return {elan4374Descriptor,elan4374Descriptor+sizeof(elan4374Descriptor)};
}
static bool parses(const std::vector<uint8_t> &bytes) {
    Descriptor d;return d.parse(bytes.data(),bytes.size());
}
// Add an independent vendor collection, or one sharing a transducer's report ID.
static void appendInput(std::vector<uint8_t> &bytes,uint8_t report,uint32_t count,uint8_t size=8,bool touch=false) {
    const uint8_t items[]={
        0x06,uint8_t(touch?0x0d:0x0b),uint8_t(touch?0:0xff),
        0x09,uint8_t(touch?0x04:0x36),0xa1,1,0x85,report,
        0x15,0,0x26,0xff,0,0x75,size,
        0x97,uint8_t(count),uint8_t(count>>8),uint8_t(count>>16),uint8_t(count>>24),
        0x09,0x36,0x81,2,0xc0
    };
    bytes.insert(bytes.end(),items,items+sizeof(items));
}
template<size_t N> static void bits(uint8_t (&bytes)[N],unsigned bit,unsigned size,uint32_t value) {
    assert(bit+size<=N*8&&size<=32);
    for(unsigned i=0;i<size;i++) {
        const uint8_t mask=uint8_t(1u<<((bit+i)%8));
        auto &byte=bytes[(bit+i)/8];
        byte=uint8_t((byte&~mask)|(((value>>i)&1)?mask:0));
    }
}
static const Field &field(const Descriptor &d,uint8_t report,uint8_t group,Role role) {
    for(unsigned i=0;i<d.fieldCount;i++)
        if(d.fields[i].report==report&&d.fields[i].group==group&&d.fields[i].role==role)return d.fields[i];
    assert(false);return d.fields[0];
}
int main() {
    Descriptor d;assert(d.parse(elan4374Descriptor,sizeof(elan4374Descriptor)));
    assert(d.hasTouch&&d.hasPen&&d.confidence&&d.numbered);
    assert(d.fieldCount==38&&d.groups==8);
    assert(d.inputBits[1]==488&&d.touchGroups[1]==0x3e);
    assert(d.inputBits[7]==184&&d.penGroups[7]==0x80);
    // These byte-array vendor reports are not touch/pen, nor decoded as such.
    const uint8_t vendorIDs[]={0x34,0x35,0x36};
    const unsigned counts[]={2046,4094,7487};
    for(unsigned i=0;i<3;i++) {
        const uint8_t report[]={vendorIDs[i]};Packet p;
        assert(d.inputBits[vendorIDs[i]]==8+8*counts[i]);
        assert(!d.touchGroups[vendorIDs[i]]&&!d.penGroups[vendorIDs[i]]);
        assert(!d.relevant(report,sizeof(report))&&!d.decode(report,sizeof(report),p));
    }
    // Five parallel finger records. Linux repeats a lone Usage X/Y across the
    // two values of each axis field: position first, tool center second.
    uint8_t touch[61]{};touch[0]=1;
    for(unsigned i=0;i<5;i++) {
        const unsigned base=8+88*i;
        const auto &x=field(d,1,uint8_t(i+1),Role::X);
        const auto &y=field(d,1,uint8_t(i+1),Role::Y);
        assert(x.bit==base+24&&y.bit==base+56&&x.size==16&&y.size==16);
        assert(x.minimum==0&&x.maximum==4020&&y.minimum==0&&y.maximum==2700);
        bits(touch,base,1,1);bits(touch,base+2,5,i+1);bits(touch,base+7,1,1);
        bits(touch,base+24,16,4020);bits(touch,base+56,16,2700);
        // Tool centers stay zero, deliberately unlike the primary coordinates.
    }
    bits(touch,448,32,123456);bits(touch,480,8,5);
    Packet p;assert(d.decode(touch,sizeof(touch),p));
    assert(p.hasTouch&&!p.hasPen&&p.records==5&&p.hasCount&&p.count==5&&p.hasScan&&p.scan==123456);
    for(unsigned i=0;i<5;i++)
        assert(p.contacts[i].id==i+1&&p.contacts[i].tip&&p.contacts[i].confidence&&
               p.contacts[i].x==32767&&p.contacts[i].y==32767);
    bits(touch,480,8,11);assert(!d.decode(touch,sizeof(touch),p)); // unchanged contact cap
    // Actual pen packing includes a vendor byte before signed 16-bit tilt.
    uint8_t pen[23]{};pen[0]=7;bits(pen,8,5,31);
    bits(pen,16,16,17152);bits(pen,32,16,11520);bits(pen,48,16,4096);
    bits(pen,72,16,uint16_t(-4500));bits(pen,88,16,9000);bits(pen,104,16,42);
    assert(d.decode(pen,sizeof(pen),p)&&p.hasPen&&!p.hasTouch);
    assert(p.pen.range&&p.pen.tip&&p.pen.barrel&&p.pen.invert&&p.pen.eraser);
    assert(p.pen.x==65535&&p.pen.y==65535&&p.pen.hasPressure&&p.pen.pressure==65535);
    assert(p.pen.hasTiltX&&p.pen.hasTiltY&&p.pen.tiltX==-45*65536&&p.pen.tiltY==90*65536);
    assert(p.hasScan&&p.scan==42);

    // No wrapping/truncation of ignored layouts: include report-ID byte and
    // accumulated Inputs, not just each individual count*size.
    auto bytes=captured();appendInput(bytes,0x37,8190);assert(parses(bytes));
    bytes=captured();appendInput(bytes,0x37,8191);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x36,703);assert(parses(bytes));
    bytes=captured();appendInput(bytes,0x36,704);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,0xffffffffu);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,0);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,1,0);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,1,33);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,7487);
    bytes.insert(bytes.end()-3,{0x19,2,0x29,1});assert(!parses(bytes)); // inverted vendor usage range
    bytes=captured();bytes.insert(bytes.end(),{0x97,0xff,0xff,0xff});assert(!parses(bytes)); // truncated count
    // Preserve the 1024-value transducer work bound, even for unmapped usages.
    bytes=captured();appendInput(bytes,0x37,1024,8,true);assert(parses(bytes));
    bytes=captured();appendInput(bytes,0x37,1025,8,true);assert(!parses(bytes));
    bytes=captured();appendInput(bytes,0x37,1024,32,true);assert(!parses(bytes));
    // A vendor suffix sharing touch report 1 must retain the 4096-byte limit.
    bytes=captured();appendInput(bytes,1,4035);assert(parses(bytes));
    bytes=captured();appendInput(bytes,1,4036);assert(!parses(bytes));
    // The same restriction applies if the vendor collection precedes touch.
    bytes.clear();appendInput(bytes,1,4036);
    bytes.insert(bytes.end(),elan4374Descriptor,elan4374Descriptor+sizeof(elan4374Descriptor));
    assert(!parses(bytes));

    // Real-fixture mutations still reject arrays, inverted ranges, duplicate
    // state fields, missing mandatory state, delimiters and broken nesting.
    bytes=captured();assert(bytes[24]==0x81&&bytes[25]==2);bytes[25]=0;assert(!parses(bytes));
    bytes=captured();assert(bytes[16]==0x15);bytes[17]=2;assert(!parses(bytes));
    bytes=captured();assert(bytes[40]==0x09&&bytes[41]==0x47);bytes[41]=0x51;assert(!parses(bytes));
    bytes=captured();assert(bytes[14]==0x09&&bytes[15]==0x42);bytes[15]=0x43;assert(!parses(bytes));
    bytes=captured();bytes.insert(bytes.end(),{0xa9,1});assert(!parses(bytes));
    bytes=captured();bytes.pop_back();assert(!parses(bytes));
    puts("Captured Elan 04f3:4374 descriptor, touch/pen packing and strict layout bounds tests passed");
}
