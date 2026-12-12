// SPDX-License-Identifier: BSD-3-Clause
// #641 bigsurf-pen-session settings: the Mapper the helper runs on every
// decoded sample, feeding the same BigSurfPen::Events state machine.
#include "PenSettings.hpp"
#include <vector>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdio>
using namespace BigSurfPen;
int main(){
 Mapper m;
 for(int32_t v:{0,1,255,256,32768,49151,65534,65535})assert(m.pressure(v)==v); // linear is the identity
 Settings s;s.curve=Curve::Soft;m.configure(s);
 assert(m.pressure(0)==0&&m.pressure(65535)==65535);
 assert(m.pressure(32768)>54000&&m.pressure(32768)<56000);   // ~0.84 at half force
 s.curve=Curve::Firm;m.configure(s);
 assert(m.pressure(32768)>10000&&m.pressure(32768)<11500);   // ~0.16
 assert(m.pressure(0)==0&&m.pressure(65535)==65535&&m.pressure(-5)==0&&m.pressure(70000)==65535);
 for(auto c:{Curve::Soft,Curve::Firm}){s.curve=c;m.configure(s);
  for(int32_t v=0;v<65535;v+=97)assert(m.pressure(v)<=m.pressure(v+97));} // monotonic, so strokes never invert
 // #957 custom points: the presets' own points give the presets' tables exactly,
 // diagonal points are the identity, and any points in the unit square map
 // monotonically onto 0..65535 with the ends fixed.
 for(auto c:{Curve::Soft,Curve::Firm}){
  Mapper pre,cus;Settings a;a.curve=c;pre.configure(a);Settings b;b.curve=Curve::Custom;b.points=preset(c);cus.configure(b);
  for(int i=0;i<=256;i++)assert(pre.table[i]==cus.table[i]);
  for(int32_t v=0;v<=65535;v+=331)assert(pre.pressure(v)==cus.pressure(v));}
 {Mapper mm;Settings t;t.curve=Curve::Custom;t.points={.3,.3,.7,.7};mm.configure(t);
  for(int32_t v:{0,1,1000,32768,65535})assert(mm.pressure(v)==v);
  assert(mm.pressure(-1)==0&&mm.pressure(70000)==65535);}
 {const double grid[]={0,.1,.5,.9,1};unsigned curves=0;
  for(double x1:grid)for(double y1:grid)for(double x2:grid)for(double y2:grid){
   Mapper mm;Settings t;t.curve=Curve::Custom;t.points={x1,y1,x2,y2};mm.configure(t);++curves;
   assert(mm.pressure(0)==0&&mm.pressure(65535)==65535&&mm.pressure(-9)==0&&mm.pressure(99999)==65535);
   for(int32_t v=0;v<65535;v+=257)assert(mm.pressure(v)<=mm.pressure(v+257)&&mm.pressure(v)>=0&&mm.pressure(v)<=65535);}
  assert(curves==625);}
 // Points outside the square, or not numbers, are refused and the custom curve is linear.
 for(CurvePoints bad:{CurvePoints{-.1,0,1,1},CurvePoints{0,0,1,1.5},CurvePoints{NAN,0,1,1},CurvePoints{0,INFINITY,1,1}}){
  assert(!bad.valid());Mapper mm;Settings t;t.curve=Curve::Custom;t.points=bad;mm.configure(t);
  assert(mm.identity&&mm.pressure(32768)==32768);}
 {Settings a,b;a.curve=b.curve=Curve::Custom;b.points={0,.5,.5,1};assert(!(a==b));
  a.curve=b.curve=Curve::Firm;assert(a==b);}    // points matter only to a custom curve
 Curve c=Curve::Linear;assert(parse("firm",c)&&c==Curve::Firm&&!parse("hard",c)&&c==Curve::Firm);
 assert(parse("custom",c)&&c==Curve::Custom&&!std::strcmp(name(Curve::Custom),"custom"));
 Barrel b=Barrel::RightClick;assert(parse("middle-click",b)&&b==Barrel::MiddleClick&&!parse("",b));
 EraserEnd e=EraserEnd::Erase;assert(parse("undo",e)&&e==EraserEnd::Undo);
 for(auto x:{Barrel::RightClick,Barrel::MiddleClick,Barrel::Eraser,Barrel::None}){Barrel y=Barrel::None;assert(parse(name(x),y)&&y==x);}

 std::vector<Event> events;std::vector<BigSurfTouch::Pen> values;
 auto send=[&](Event ev,const BigSurfTouch::Pen &v){events.push_back(ev);values.push_back(v);};
 auto clear=[&]{events.clear();values.clear();};
 BigSurfTouch::Pen base{};base.range=base.hasPressure=base.hasTiltX=base.hasTiltY=true;
 base.x=1000;base.y=2000;base.pressure=32768;base.tiltX=20*65536;base.tiltY=-10*65536;
 auto feed=[&](Mapper &mm,Events &st,BigSurfTouch::Pen p){bool u=mm.apply(p);st.accept(p,send);return u;};

 // Barrel as eraser: holding the button turns the pen into the eraser tool.
 {Mapper mm;Settings t;t.barrel=Barrel::Eraser;mm.configure(t);Events st;
  auto p=base;feed(mm,st,p);clear();
  p.barrel=true;feed(mm,st,p);assert((events==std::vector<Event>{Event::Leave,Event::Enter,Event::Move}));
  assert(Events::eraser(values[1])&&!values[1].barrel);
  clear();p.tip=true;feed(mm,st,p);assert((events==std::vector<Event>{Event::LeftDown})&&Events::eraser(values[0]));
  clear();p.tip=p.barrel=false;feed(mm,st,p);
  assert((events==std::vector<Event>{Event::LeftUp,Event::Leave,Event::Enter,Event::Move})&&!Events::eraser(values[2]));}
 // Barrel none: no right button ever.
 {Mapper mm;Settings t;t.barrel=Barrel::None;mm.configure(t);Events st;
  auto p=base;p.barrel=true;feed(mm,st,p);clear();p.tip=true;feed(mm,st,p);
  assert((events==std::vector<Event>{Event::LeftDown})&&!Events::right(values[0]));}
 // Eraser end none and undo: the eraser hovers, its contact clicks nothing;
 // undo fires once per contact.
 for(auto end:{EraserEnd::None,EraserEnd::Undo}){
  Mapper mm;Settings t;t.eraser=end;mm.configure(t);Events st;clear();
  auto p=base;p.invert=true;assert(!feed(mm,st,p));assert(events[0]==Event::Enter&&Events::eraser(values[0]));
  clear();p.tip=true;bool u=feed(mm,st,p);assert(u==(end==EraserEnd::Undo));
  for(auto ev:events)assert(ev!=Event::LeftDown);
  p.pressure=40000;assert(!feed(mm,st,p));                  // held contact: no repeat
  p.tip=false;assert(!feed(mm,st,p));p.eraser=true;          // Eraser usage as the contact bit
  assert(feed(mm,st,p)==(end==EraserEnd::Undo));
  assert(mm.undoKeys==(end==EraserEnd::Undo?2u:0u));
  p=base;p.tip=true;clear();assert(!feed(mm,st,p));          // the pen tip still draws
  assert(events.back()==Event::LeftDown);}
 // Tilt off: no tilt values or capability bits reach the event stream.
 {Mapper mm;Settings t;t.tilt=false;mm.configure(t);Events st;clear();
  feed(mm,st,base);assert(!values[0].hasTiltX&&!values[0].hasTiltY&&values[0].tiltX==0&&values[0].tiltY==0);}
 // Firm curve on the pressure that Events forwards.
 {Mapper mm;Settings t;t.curve=Curve::Firm;mm.configure(t);Events st;clear();
  auto p=base;p.tip=true;feed(mm,st,p);assert(values.back().pressure==mm.pressure(32768)&&values.back().pressure<12000);}
 puts("PASS pen settings: Bezier pressure curves (linear identity, soft/firm, custom points equal to the presets, 625 custom curves monotonic and clamped, invalid points linear), choice names, barrel as eraser/none, eraser end none/undo once per contact, tilt off");
}
