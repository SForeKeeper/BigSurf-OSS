#include "TouchFrames.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>
using namespace BigSurfTouch;
// One finger slot + Count/Scan, followed by an independent pen report. These
// are deliberately synthetic; hardware report descriptors are acceptance data.
static const uint8_t descriptor[]={
  0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,1,
  0x09,0x22,0xa1,2,0x15,0,0x25,1,0x75,1,0x95,2,0x09,0x42,0x09,0x47,0x81,2,
  0x75,6,0x95,1,0x81,3,
  0x09,0x51,0x25,255,0x75,8,0x81,2,
  0x05,1,0x09,0x30,0x09,0x31,0x26,0xff,0x7f,0x75,16,0x95,2,0x81,2,0xc0,
  0x05,0x0d,0x09,0x54,0x25,10,0x75,8,0x95,1,0x81,2,
  0x09,0x56,0x26,0xff,0x7f,0x75,16,0x81,2,0xc0,
  0x09,2,0xa1,1,0x85,2,0x09,0x20,0xa1,0,
  0x15,0,0x25,1,0x75,1,0x95,5,0x09,0x42,0x09,0x32,0x09,0x44,0x09,0x45,0x09,0x3c,0x81,2,
  0x75,3,0x95,1,0x81,3,
  0x05,1,0x09,0x30,0x09,0x31,0x15,0,0x26,0xff,0x7f,0x75,16,0x95,2,0x81,2,
  0x05,0x0d,0x09,0x30,0x26,0xff,0x0f,0x95,1,0x81,2,
  0x09,0x3d,0x09,0x3e,0x15,0xa6,0x25,90,0x75,8,0x95,2,0x81,2,0xc0,0xc0
};
int main(){
 Descriptor d;assert(d.parse(descriptor,sizeof(descriptor)));assert(d.hasTouch&&d.hasPen&&d.confidence);
 uint8_t touch[]={1,3,7,0xff,0x7f,0,0,2,17,0};Packet p;
 assert(d.decode(touch,sizeof(touch),p));assert(p.records==1&&p.count==2&&p.scan==17&&p.contacts[0].x==32767);
 Frames f;Frame frame;assert(f.accept(p,frame)==Result::Pending);
 touch[2]=8;touch[7]=0;touch[8]=18;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Ready);assert(frame.count==2&&f.scan==18);
 // Out-of-bounds X=0xffff (> 0x7fff) is clamped (hid-input.c), on inactive and active slots alike.
 touch[1]=0;touch[3]=0xff;touch[4]=0xff;assert(d.decode(touch,sizeof(touch),p)&&!p.contacts[0].tip);
 touch[1]=3;assert(d.decode(touch,sizeof(touch),p)&&p.contacts[0].tip&&p.contacts[0].x==32767);
 // Long reports are truncated and short ones zero-padded (hid_report_raw_event).
 {uint8_t longer[sizeof(touch)+4]{};memcpy(longer,touch,sizeof(touch));assert(d.decode(longer,sizeof(longer),p)&&p.contacts[0].x==32767);}
 assert(d.decode(touch,sizeof(touch)-2,p));
 touch[3]=0xff;touch[4]=0x7f;
 touch[7]=2;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Pending);
 touch[7]=0;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Ready&&frame.count==1&&f.duplicates==1); // repeated ID: first kept (MT_QUIRK_IGNORE_DUPLICATES)
 touch[7]=1;touch[1]=1;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Ready&&frame.count==0); // confidence filter
 touch[1]=3;assert(d.decode(touch,sizeof(touch),p));assert(f.pen(true));assert(f.accept(p,frame)==Result::Ignored);assert(!f.pen(false));assert(f.accept(p,frame)==Result::Ready);
 touch[7]=0;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Invalid); // count zero with a tip: a cut frame's tail
 touch[1]=2;assert(d.decode(touch,sizeof(touch),p));assert(f.accept(p,frame)==Result::Ready&&frame.count==0); // release-all sentinel
 uint8_t pen[]={2,31,0xff,0x7f,0,0,0xff,0x0f,0xa6,90};
 assert(d.decode(pen,sizeof(pen),p));assert(p.hasPen&&!p.hasTouch&&p.pen.range&&p.pen.eraser&&p.pen.invert&&p.pen.barrel);
 assert(p.pen.x==65535&&p.pen.pressure==65535&&p.pen.tiltX==-90*65536&&p.pen.tiltY==90*65536);
 pen[8]=91;assert(d.decode(pen,sizeof(pen),p)&&p.pen.tiltX==90*65536); // clamped to the logical maximum
 // Out-of-range pen (range=0, tip=0) with out-of-bounds tilt/coords decodes cleanly.
 pen[1]=0;assert(d.decode(pen,sizeof(pen),p)&&!p.pen.range&&!p.pen.tip);
 pen[1]=31;pen[8]=0;assert(d.decode(pen,sizeof(pen)-1,p));pen[0]=3;assert(!d.decode(pen,sizeof(pen),p));
 // Finger collection with duplicate X/Y (ABS_MT_TOOL_X/Y after ABS_MT_POSITION_X/Y) and 0x26 0xff 0xff before 0x15 0x00.
 const uint8_t toolCenterDesc[]={
   0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,1,
   0x09,0x22,0xa1,2,0x15,0xa6,0x26,0xff,0xff,0x15,0,0x25,1,0x75,1,0x95,2,0x09,0x42,0x09,0x47,0x81,2,
   0x75,6,0x95,1,0x81,3,
   0x09,0x51,0x25,255,0x75,8,0x81,2,
   0x05,1,0x15,0xa6,0x26,0xff,0xff,0x15,0,0x09,0x30,0x09,0x31,0x75,16,0x95,2,0x81,2,
   0x09,0x30,0x09,0x31,0x75,16,0x95,2,0x81,2,0xc0,0xc0
 };
 Descriptor td;assert(td.parse(toolCenterDesc,sizeof(toolCenterDesc))&&td.hasTouch);
 const uint8_t toolTouch[]={1,3,5,0xff,0xff,0,0,0x12,0x34,0x56,0x78};
 assert(td.decode(toolTouch,sizeof(toolTouch),p)&&p.records==1&&p.contacts[0].x==32767&&p.contacts[0].y==0);
 for(size_t n=0;n<sizeof(descriptor);n++){Descriptor truncated;if(truncated.parse(descriptor,n))assert(!truncated.hasPen);}
 uint8_t copy[sizeof(descriptor)];memcpy(copy,descriptor,sizeof(copy));copy[0]=0xfe;assert(!d.parse(copy,sizeof(copy)));
 Field tilt{};tilt.minimum=-9000;tilt.maximum=9000;tilt.physicalMin=-90;tilt.physicalMax=90;tilt.unit=0x14;int32_t value;
 assert(Descriptor::tilt(-4500,tilt,value)&&value==-45*65536);
 tilt.unit=0x11;assert(!Descriptor::tilt(0,tilt,value));
 puts("Touch descriptor, hybrid frames, confidence, proximity and signed tilt tests passed");
}
