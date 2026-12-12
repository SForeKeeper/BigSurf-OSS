// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "TouchDescriptor.hpp"
namespace BigSurfPen {
constexpr unsigned reportSize=32;
inline void put32(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=uint8_t(v>>(8*i));}
inline uint32_t get32(const uint8_t *p){uint32_t v=0;for(unsigned i=0;i<4;i++)v|=uint32_t(p[i])<<(8*i);return v;}
inline void encode(uint8_t *out,BigSurfTouch::Pen p,uint32_t sequence,uint16_t device=0,uint16_t tablet=0) {
    for(unsigned i=0;i<reportSize;i++)out[i]=0;
    if(!p.range){p.tip=p.barrel=p.eraser=false;p.pressure=0;}
    out[0]=1;out[1]=1;out[2]=uint8_t(p.range|(p.tip<<1)|(p.barrel<<2)|(p.eraser<<3)|(p.invert<<4));
    out[3]=uint8_t(p.hasPressure|(p.hasTiltX<<1)|(p.hasTiltY<<2));put32(out+4,sequence);put32(out+8,p.id);
    out[12]=uint8_t(p.x);out[13]=uint8_t(p.x>>8);out[14]=uint8_t(p.y);out[15]=uint8_t(p.y>>8);
    out[26]=uint8_t(device);out[27]=uint8_t(device>>8);out[28]=uint8_t(tablet);out[29]=uint8_t(tablet>>8);
    out[16]=uint8_t(p.pressure);out[17]=uint8_t(p.pressure>>8);put32(out+18,uint32_t(p.tiltX));put32(out+22,uint32_t(p.tiltY));
}
inline bool decode(const uint8_t *p,size_t length,BigSurfTouch::Pen &out,uint32_t &sequence) {
    if(!p||length!=reportSize||p[0]!=1||p[1]!=1||(p[2]&0xe0)||(p[3]&0xf8))return false;
    for(unsigned i=30;i<reportSize;i++)if(p[i])return false;
    BigSurfTouch::Pen pen{};pen.range=p[2]&1;pen.tip=p[2]&2;pen.barrel=p[2]&4;pen.eraser=p[2]&8;pen.invert=p[2]&16;
    pen.hasPressure=p[3]&1;pen.hasTiltX=p[3]&2;pen.hasTiltY=p[3]&4;
    pen.id=get32(p+8);pen.x=p[12]|int32_t(p[13])<<8;pen.y=p[14]|int32_t(p[15])<<8;
    pen.pressure=p[16]|int32_t(p[17])<<8;pen.tiltX=int32_t(get32(p+18));pen.tiltY=int32_t(get32(p+22));
    if(pen.tiltX < -90*65536||pen.tiltX>90*65536||pen.tiltY < -90*65536||pen.tiltY>90*65536)return false;
    if(!pen.range&&(pen.tip||pen.barrel||pen.eraser||pen.pressure))return false;
    out=pen;sequence=get32(p+4);return true;
}
// Report 2: one touch pointer event (0..32767 in the target screen's logical frame,
// button mask 1 primary, 2 secondary). Bytes 12..15 carry the bound CGDirectDisplayID
// for BigSurfVirtualTouch, or 0 for the built-in panel (#688, #814).
// Report 3 (output, helper to kernel): byte 2 is 1 while the helper takes those events;
// bytes 4..7 acknowledge the last report 2 sequence it has posted (0: none).
constexpr uint8_t pointerReport=2,routeReport=3;
struct TouchPointer {int32_t x=0,y=0;uint32_t buttons=0,displayID=0;};
inline void encodePointer(uint8_t *out,const TouchPointer &t,uint32_t sequence) {
    for(unsigned i=0;i<reportSize;i++)out[i]=0;
    out[0]=pointerReport;out[1]=1;out[2]=uint8_t(t.buttons&3);put32(out+4,sequence);
    out[8]=uint8_t(t.x);out[9]=uint8_t(t.x>>8);out[10]=uint8_t(t.y);out[11]=uint8_t(t.y>>8);
    put32(out+12,t.displayID);
}
inline bool decodePointer(const uint8_t *p,size_t length,TouchPointer &out,uint32_t &sequence) {
    if(!p||length!=reportSize||p[0]!=pointerReport||p[1]!=1||(p[2]&0xfc)||p[3])return false;
    for(unsigned i=16;i<reportSize;i++)if(p[i])return false;
    TouchPointer t;t.buttons=p[2];t.x=p[8]|int32_t(p[9])<<8;t.y=p[10]|int32_t(p[11])<<8;
    t.displayID=get32(p+12);
    if(t.x>32767||t.y>32767)return false;
    out=t;sequence=get32(p+4);return true;
}
inline void encodeRoute(uint8_t *out,bool helper,uint32_t ack=0) {
    for(unsigned i=0;i<reportSize;i++)out[i]=0;out[0]=routeReport;out[1]=1;out[2]=helper;put32(out+4,ack);
}
inline bool decodeRoute(const uint8_t *p,size_t length,bool &helper,uint32_t &ack) {
    if(!p||length!=reportSize||p[0]!=routeReport||p[1]!=1||p[2]>1||p[3])return false;
    for(unsigned i=8;i<reportSize;i++)if(p[i])return false;
    helper=p[2];ack=get32(p+4);return true;
}
}
