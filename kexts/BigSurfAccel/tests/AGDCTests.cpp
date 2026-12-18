// Compile the production AGDC association and reply against host IOKit doubles.
#define BIGSURF_ACCEL_KEXT 1
#include "../src/AGDC.cpp"
#include "../../BigSurfXe/tests/core/Check.hpp"
#include <cstring>
OSObject truth; OSObject *kOSBooleanTrue=&truth;static int planeTag;const IORegistryPlane *gIOServicePlane=reinterpret_cast<const IORegistryPlane *>(&planeTag);static int baseStarts=0;static bool baseFails=false;
bool AppleGraphicsDeviceControl::start(IOService *){++baseStarts;auto agdc=static_cast<BigSurfAGDC *>(this);
 BigSurfAGDCCapability cap{};unsigned long size=sizeof cap;
 CHECK_EQ(agdc->vendor_doDeviceAttribute(0x980,nullptr,0,reinterpret_cast<unsigned long *>(&cap),&size,nullptr),0);
 CHECK(cap.pci && cap.framebuffers[0]);return !baseFails;}
int main(){
 IOPCIDevice pci;IOFramebuffer fb;IOService nub;fb.provider=&pci;pci.id=10;fb.id=20;BigSurfAccel accel,headless;accel.fFramebuffers[0]=&fb;accel.fFramebufferCount=1;
 BigSurfAGDC other;CHECK(!other.start(&nub));CHECK_EQ(baseStarts,0);
 BigSurfAGDC absent;CHECK(!absent.start(&headless));CHECK_EQ(baseStarts,0);
 BigSurfAGDC failed;baseFails=true;CHECK(!failed.start(&accel));baseFails=false;CHECK_EQ(baseStarts,1);
 BigSurfAGDC agdc;CHECK(agdc.start(&accel));CHECK_EQ(pci.refs,1);CHECK_EQ(fb.refs,1);
 BigSurfAGDCVendor v{};unsigned long size=sizeof v;CHECK_EQ(agdc.vendor_doDeviceAttribute(1,nullptr,0,reinterpret_cast<unsigned long *>(&v),&size,nullptr),0);
 CHECK_EQ(v.vendorID,0x8086u);CHECK_EQ(v.vendorClass,2u);CHECK(!std::strcmp(v.vendor,"Intel"));
 BigSurfAGDCCapability cap{};size=sizeof cap;CHECK_EQ(agdc.vendor_doDeviceAttribute(0x980,nullptr,0,reinterpret_cast<unsigned long *>(&cap),&size,nullptr),0);
 CHECK_EQ(cap.portMask,2u);CHECK_EQ(cap.maxFramebuffers,1u);CHECK(cap.pci==&pci && cap.framebuffers[0]==&fb && !cap.framebuffers[1]);CHECK_EQ(cap.countA,1u);CHECK_EQ(agdc.report,3);
 size=1;CHECK_EQ(agdc.vendor_doDeviceAttribute(0x980,nullptr,0,reinterpret_cast<unsigned long *>(&cap),&size,nullptr),kIOReturnBadArgument);
 // 0x921: the logical device of framebuffer 0 at the current mode; flags bit 0 is what IOPresentment tests.
 fb.width=2880;fb.height=1920;BigSurfAGDCLinkConfig link{};link.id=0;size=sizeof link;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.hActive,2880u);CHECK_EQ(link.timing.vActive,1920u);CHECK(link.flags&1);CHECK_EQ(link.groupID,-1);CHECK_EQ(link.port,1u);CHECK_EQ(link.state,1u);
 const uint64_t lines=1920+link.timing.vBlanking;CHECK_EQ(link.timing.pixelClock,uint64_t(2880+160)*lines*60);
 CHECK((link.timing.vBlanking*1000000ull)/(lines*60)>=460);
 BigSurfAGDCLinkConfig second{};second.id=1;size=sizeof second;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&second),sizeof second,reinterpret_cast<unsigned long *>(&second),&size,nullptr),kIOReturnBadArgument);
 // The panel timing DisplayEarly publishes (PanelFacts.hpp order) replaces the synthesized one at its own size.
 const uint64_t fields[10]={355500000,2880,3000,2928,2960,1920,1975,1923,1929,1};OSNumber numbers[10]={OSNumber(fields[0]),OSNumber(fields[1]),
  OSNumber(fields[2]),OSNumber(fields[3]),OSNumber(fields[4]),OSNumber(fields[5]),OSNumber(fields[6]),OSNumber(fields[7]),OSNumber(fields[8]),OSNumber(fields[9])};
 OSArray panel;for(auto &n:numbers) panel.items[panel.count++]=&n;pci.panel=&panel;link=BigSurfAGDCLinkConfig{};size=sizeof link;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.pixelClock,355500000ull);CHECK_EQ(link.timing.minPixelClock,355500000ull);CHECK_EQ(link.timing.maxPixelClock,355500000ull);
 CHECK_EQ(link.timing.hActive,2880u);CHECK_EQ(link.timing.hBlanking,120u);CHECK_EQ(link.timing.hSyncOffset,48u);CHECK_EQ(link.timing.hSyncPulseWidth,32u);
 CHECK_EQ(link.timing.vActive,1920u);CHECK_EQ(link.timing.vBlanking,55u);CHECK_EQ(link.timing.vSyncOffset,3u);CHECK_EQ(link.timing.vSyncPulseWidth,6u);
 CHECK_EQ(link.timing.hSyncConfig,1u);CHECK_EQ(link.timing.vSyncConfig,0u);CHECK(link.flags&1);CHECK_EQ(panel.refs,1);
 fb.width=1440;fb.height=960;link=BigSurfAGDCLinkConfig{};size=sizeof link;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.hActive,1440u);CHECK_EQ(link.timing.hBlanking,160u);CHECK_EQ(link.timing.pixelClock,uint64_t(1440+160)*(960+link.timing.vBlanking)*60);
 panel.count=9;fb.width=2880;fb.height=1920;link=BigSurfAGDCLinkConfig{};size=sizeof link;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.hBlanking,160u);CHECK_EQ(panel.refs,1);panel.count=10;
 fb.modeResult=kIOReturnNotReady;link.id=0;size=sizeof link;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),kIOReturnNotReady);
 fb.modeResult=kIOReturnSuccess;
 // 0x711: the plane scaler is answered at the mode size; the other capability types are refused.
 static BigSurfAGDCExtendedCapability ext{};ext.fbIndex=0;ext.type=0x10;size=sizeof ext;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
 uint32_t word;std::memcpy(&word,ext.entry[0]+0x28,4);CHECK_EQ(word,2880u);std::memcpy(&word,ext.entry[0]+0x24,4);CHECK_EQ(word,1920u);CHECK_EQ(ext.count,1u);CHECK_EQ(ext.type,0x10u);
 // #128 X5b/X6b: a head that does not take 'l10r' lists 'BGRA' without it in both size records; one whose framebuffer
 // says it takes 'l10r' lists it, and the word is published on that framebuffer.
 auto formatWords=[](const BigSurfAGDCExtendedCapability &e,uint32_t want){uint32_t a,b;std::memcpy(&a,e.entry[0]+0x34,4);std::memcpy(&b,e.entry[0]+0x1bc,4);CHECK_EQ(a,want);CHECK_EQ(b,want);};
 formatWords(ext,0x50005u);CHECK_EQ(fb.planeFormats,0x50005u);
 fb.l10r=kOSBooleanTrue;size=sizeof ext;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
 formatWords(ext,0x70007u);CHECK_EQ(fb.planeFormats,0x70007u);fb.l10r=nullptr;
 ext.type=0x11;size=sizeof ext;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),kIOReturnUnsupported);
 // #604: type 2 only with bigsurf-gamma=1 and a framebuffer that takes IOPresentment's gamma; type 1 always refused.
 {auto ask=[&](uint32_t type){ext=BigSurfAGDCExtendedCapability{};ext.type=type;ext.count=8;size=sizeof ext;
   return agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr);};
  fb.postGamma=kOSBooleanTrue;CHECK_EQ(ask(2),kIOReturnUnsupported);testGammaArg=2;CHECK_EQ(ask(2),kIOReturnUnsupported);
  testGammaArg=1;fb.postGamma=nullptr;CHECK_EQ(ask(2),kIOReturnUnsupported);fb.postGamma=kOSBooleanTrue;CHECK_EQ(ask(1),kIOReturnUnsupported);
  CHECK_EQ(ask(4),kIOReturnUnsupported);
  CHECK_EQ(ask(2),0);CHECK_EQ(ext.type,2u);CHECK_EQ(ext.count,1u);
  auto word=[&](unsigned at){uint32_t v;std::memcpy(&v,ext.entry[0]+at,4);return v;};
  CHECK_EQ(word(0x00),0x101001u);CHECK_EQ(word(0x04),1u);CHECK_EQ(word(0x08),0u);CHECK_EQ(word(0x10),0x10u);CHECK_EQ(word(0x14),0u);
  CHECK_EQ(word(0x18),0u);CHECK_EQ(word(0x20),0u);CHECK_EQ(word(0x24),0x3f800000u);CHECK_EQ(word(0x28),1024u);CHECK_EQ(word(0x2c),0u);
  // the panel timing above: 355.5 MHz / (3000 x 1975) + 1 = 60 + 1 Hz; 3000 / 61 = 49.18 ms
  CHECK_EQ(fb.postGammaRefresh,61u);CHECK_EQ(word(0x0c),0x4244b8a8u);
  bool rest=true;for(unsigned i=0x30;i<0x32c;++i) rest=rest&&!ext.entry[0][i];for(unsigned i=0;i<0x32c;++i) rest=rest&&!ext.entry[1][i];CHECK(rest);
  testGammaArg=0;fb.postGamma=nullptr;}
 ext.type=0x10;ext.fbIndex=1;size=sizeof ext;
 CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),kIOReturnBadArgument);
 // A scaled mode (#1043): the head's mode is its 3840x2560 buffer while the panel stays lit at 2880x1920, 120 Hz
 // (711 MHz / (3000 x 1975)), and the framebuffer's detailed timing says so. The record is the lit mode's, byte for
 // byte, plus the buffer's size in hScaled/vScaled; a record made up for the buffer's size would read 60 Hz.
 {const uint64_t lit[10]={711000000,2880,3000,2928,2960,1920,1975,1923,1929,1};OSNumber litNumbers[10]={OSNumber(lit[0]),OSNumber(lit[1]),
   OSNumber(lit[2]),OSNumber(lit[3]),OSNumber(lit[4]),OSNumber(lit[5]),OSNumber(lit[6]),OSNumber(lit[7]),OSNumber(lit[8]),OSNumber(lit[9])};
  OSArray own;for(auto &n:litNumbers) own.items[own.count++]=&n;fb.own=&own;
  auto ask=[&](BigSurfAGDCLinkConfig &l){l=BigSurfAGDCLinkConfig{};size=sizeof l;
   return agdc.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&l),sizeof l,reinterpret_cast<unsigned long *>(&l),&size,nullptr);};
  auto hz=[](const BigSurfAGDCTiming &t){return t.pixelClock/(uint64_t(t.hActive+t.hBlanking)*(t.vActive+t.vBlanking));};
  // The listed mode, first from a framebuffer that answers no detailed timing, then from one that does.
  BigSurfAGDCLinkConfig everyday{},listed{},scaled{};fb.width=2880;fb.height=1920;CHECK_EQ(ask(everyday),0);
  CHECK_EQ(everyday.timing.pixelClock,711000000ull);CHECK_EQ(hz(everyday.timing),120ull);CHECK_EQ(everyday.timing.hScaled,0u);
  fb.timingResult=kIOReturnSuccess;fb.timing.flags=kIODetailedTimingValid;fb.timing.detailedInfo.v2={0,0,0,2880,1920};
  CHECK_EQ(ask(listed),0);CHECK(!std::memcmp(&listed,&everyday,sizeof listed));
  fb.width=3840;fb.height=2560;fb.timing.flags=kIODetailedTimingValid|kIOScalingInfoValid;fb.timing.detailedInfo.v2={1,3840,2560,2880,1920};
  CHECK_EQ(ask(scaled),0);CHECK_EQ(hz(scaled.timing),120ull);
  CHECK_EQ(scaled.timing.hActive,2880u);CHECK_EQ(scaled.timing.vActive,1920u);CHECK_EQ(scaled.timing.hBlanking,120u);CHECK_EQ(scaled.timing.vBlanking,55u);
  CHECK_EQ(scaled.timing.hScaled,3840u);CHECK_EQ(scaled.timing.vScaled,2560u);CHECK_EQ(scaled.timing.scalerFlags,1u);
  BigSurfAGDCLinkConfig want=everyday;want.timing.hScaled=3840;want.timing.vScaled=2560;want.timing.scalerFlags=1;
  CHECK(!std::memcmp(&scaled,&want,sizeof scaled));
  // The plane scaler entry keeps the buffer's size, and the post-gamma entry takes the lit mode's refresh + 1.
  ext=BigSurfAGDCExtendedCapability{};ext.type=0x10;size=sizeof ext;
  CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
  {uint32_t h=0,w=0;std::memcpy(&h,ext.entry[0]+0x24,4);std::memcpy(&w,ext.entry[0]+0x28,4);CHECK_EQ(w,3840u);CHECK_EQ(h,2560u);}
  testGammaArg=1;fb.postGamma=kOSBooleanTrue;ext=BigSurfAGDCExtendedCapability{};ext.type=2;size=sizeof ext;
  CHECK_EQ(agdc.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
  CHECK_EQ(fb.postGammaRefresh,121u);testGammaArg=0;fb.postGamma=nullptr;
  // A detailed timing whose scaled size is not the mode's size describes another mode: the record is not scaled.
  fb.timing.detailedInfo.v2={1,3360,2240,2880,1920};CHECK_EQ(ask(scaled),0);CHECK_EQ(scaled.timing.hActive,3840u);CHECK_EQ(scaled.timing.hScaled,0u);
  fb.own=nullptr;fb.timingResult=kIOReturnUnsupported;fb.timing=IOTimingInformation{};fb.width=2880;fb.height=1920;CHECK_EQ(own.refs,1);}
 // Two heads: one port bit and framebuffer entry each, 0x921/0x711 per framebuffer, each head on its own
 // timing (head 1 never takes DisplayEarly's panel timing below the PCI device), ids past the count refused.
 IOFramebuffer fb1;fb1.provider=&pci;fb1.id=21;fb1.width=2880;fb1.height=1920;BigSurfAccel dual;
 dual.fFramebuffers[0]=&fb;dual.fFramebuffers[1]=&fb1;dual.fFramebufferCount=2;
 BigSurfAGDC two;CHECK(two.start(&dual));cap=BigSurfAGDCCapability{};size=sizeof cap;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x980,nullptr,0,reinterpret_cast<unsigned long *>(&cap),&size,nullptr),0);
 CHECK_EQ(cap.portMask,6u);CHECK_EQ(cap.maxFramebuffers,2u);CHECK_EQ(cap.countA,2u);CHECK_EQ(cap.countD,2u);
 CHECK(cap.pci==&pci && cap.framebuffers[0]==&fb && cap.framebuffers[1]==&fb1 && !cap.framebuffers[2]);
 link=BigSurfAGDCLinkConfig{};link.id=1;size=sizeof link;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.id,1);CHECK_EQ(link.port,2u);CHECK_EQ(link.timing.hActive,2880u);CHECK_EQ(link.timing.hBlanking,160u);
 const uint64_t external[10]={148500000,1920,2200,2008,2052,1080,1125,1084,1089,3};OSNumber en[10]={OSNumber(external[0]),OSNumber(external[1]),
  OSNumber(external[2]),OSNumber(external[3]),OSNumber(external[4]),OSNumber(external[5]),OSNumber(external[6]),OSNumber(external[7]),OSNumber(external[8]),OSNumber(external[9])};
 OSArray own;for(auto &n:en) own.items[own.count++]=&n;fb1.own=&own;fb1.width=1920;fb1.height=1080;
 link=BigSurfAGDCLinkConfig{};link.id=1;size=sizeof link;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.pixelClock,148500000ull);CHECK_EQ(link.timing.hBlanking,280u);CHECK_EQ(link.timing.hSyncOffset,88u);CHECK_EQ(link.timing.vBlanking,45u);
 CHECK_EQ(link.timing.hSyncConfig,1u);CHECK_EQ(link.timing.vSyncConfig,1u);CHECK_EQ(own.refs,1);
 link=BigSurfAGDCLinkConfig{};link.id=0;size=sizeof link;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.port,1u);CHECK_EQ(link.timing.pixelClock,355500000ull);
 for(int id:{2,-1}){link=BigSurfAGDCLinkConfig{};link.id=id;size=sizeof link;
  CHECK_EQ(two.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),kIOReturnBadArgument);}
 ext.fbIndex=1;ext.type=0x10;size=sizeof ext;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
 std::memcpy(&word,ext.entry[0]+0x28,4);CHECK_EQ(word,1920u);CHECK_EQ(ext.fbIndex,1u);formatWords(ext,0x50005u);CHECK_EQ(fb1.planeFormats,0x50005u);
 fb1.l10r=kOSBooleanTrue;size=sizeof ext;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),0);
 formatWords(ext,0x70007u);CHECK_EQ(fb1.planeFormats,0x70007u);fb1.l10r=nullptr;
 ext.fbIndex=2;size=sizeof ext;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x711,reinterpret_cast<unsigned long *>(&ext),sizeof ext,reinterpret_cast<unsigned long *>(&ext),&size,nullptr),kIOReturnBadArgument);
 // A head framebuffer's own timing takes precedence for head 0 as well.
 fb.own=&own;fb.width=1920;fb.height=1080;link=BigSurfAGDCLinkConfig{};link.id=0;size=sizeof link;
 CHECK_EQ(two.vendor_doDeviceAttribute(0x921,reinterpret_cast<unsigned long *>(&link),sizeof link,reinterpret_cast<unsigned long *>(&link),&size,nullptr),0);
 CHECK_EQ(link.timing.pixelClock,148500000ull);fb.own=nullptr;pci.panel=nullptr;
 // #128 X6: switches off, an unknown command is refused and still counted: published at counts 1, 2, 4 ... 64, then every 64th.
 {uint8_t in[8]={1,2,3,4,5,6,7,8};unsigned long out=8;
  const int before=agdc.report;
  for(int i=0;i<3;++i) CHECK_EQ(agdc.vendor_doDeviceAttribute(0x922,reinterpret_cast<unsigned long *>(in),8,reinterpret_cast<unsigned long *>(in),&out,nullptr),kIOReturnUnsupported);
  CHECK_EQ(agdc.report,before+2);CHECK_EQ(agdc.fProbe->rows[0].count,3u);CHECK(!agdc.fProbe->full);
  // 0x713 without bigsurf-edr-sdp is an unanswered command too; the framebuffer is not called.
  {uint8_t sdp[20]={1,0,0,0, 0,0,0,0, 1,0xff, 0,0,0, 0,0,0x10, 1,0xff,0xff, 0};unsigned long none=0;
   CHECK_EQ(agdc.vendor_doDeviceAttribute(0x713,reinterpret_cast<unsigned long *>(sdp),20,nullptr,&none,nullptr),kIOReturnUnsupported);
   CHECK_EQ(fb.platformCalls,0);CHECK_EQ(agdc.fProbe->rows[1].cmd,0x713u);CHECK_EQ(agdc.fProbe->rows[1].in[9],0xffu);}
  // bigsurf-hdr-test: the command, its count, sizes and leading input bytes; known commands are not recorded.
  testHdrArg=1;BigSurfAGDC probed;CHECK(probed.start(&accel));testHdrArg=0;CHECK(probed.fProbe);
  CHECK_EQ(probed.vendor_doDeviceAttribute(0x922,reinterpret_cast<unsigned long *>(in),8,reinterpret_cast<unsigned long *>(in),&out,nullptr),kIOReturnUnsupported);
  CHECK_EQ(probed.vendor_doDeviceAttribute(0x922,reinterpret_cast<unsigned long *>(in),8,reinterpret_cast<unsigned long *>(in),&out,nullptr),kIOReturnUnsupported);
  CHECK_EQ(probed.vendor_doDeviceAttribute(0x713,nullptr,0,nullptr,nullptr,nullptr),kIOReturnUnsupported);
  BigSurfAGDCVendor v{};unsigned long vs=sizeof v;CHECK_EQ(probed.vendor_doDeviceAttribute(1,nullptr,0,reinterpret_cast<unsigned long *>(&v),&vs,nullptr),0);
  CHECK(std::strcmp(probed.text,"0x922 n=2 in=8 out=8 data=0102030405060708; 0x713 n=1 in=0 out=0 data=; ")==0);
  CHECK_EQ(probed.fProbe->lock->held,0);probed.free();CHECK(!probed.fProbe);}
 // #128 X6c (bigsurf-edr-sdp=1): 0x713 decoded, validated, packed as updateAndEnableEDRDIP packs it, handed to the head.
 {testEdrSdpArg=1;BigSurfAGDC edr;CHECK(edr.start(&accel));testEdrSdpArg=0;CHECK(edr.fProbe->edrSdp);
  auto send=[&](const uint8_t (&b)[20],unsigned long n){unsigned long none=0;
   return edr.vendor_doDeviceAttribute(0x713,reinterpret_cast<unsigned long *>(const_cast<uint8_t *>(b)),n,nullptr,&none,nullptr);};
  // CoreDisplay's first packet (InitializeBrightnessControl): dimming 1.0, backlight invalid, contrast 0x1000 invalid,
  // reference white 1.0 -- the row the plan predicts for boot E.
  const uint8_t first[20]={1,0,0,0, 0,0,0,0, 1,0xff, 0,0,0, 0,0,0x10, 1,0xff,0xff, 0};
  CHECK_EQ(send(first,20),kIOReturnSuccess);CHECK_EQ(fb.platformCalls,1);CHECK(!std::strcmp(fb.platformName,"BigSurfEDRSDP"));
  {bsaccel::EdrSdpRequest r;std::memcpy(&r,fb.platformArg,sizeof r);CHECK_EQ(r.version,1u);
   const uint8_t want[36]={0,4,0x20,0, 0x10,0x08,0xff,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0xff,0xff, 0,0,0,0};
   CHECK(!std::memcmp(r.sdp,want,36));}
  CHECK_EQ(edr.fProbe->edr[0].count,1u);CHECK_EQ(edr.fProbe->edr[0].last.referenceWhite,0xffffu);CHECK_EQ(edr.fProbe->edr[0].last.maxDimming,0xffu);
  // SetEDRScaleFactor: every field valid; backlight 600 cd/m2 = e 13, m 704 = 0xd2c0; reference white 0.5; contrast 1.0.
  const uint8_t all[20]={1,0,0,0, 0,0,0,0, 1,0x55, 1,0xc0,0xd2, 1,0,0x10, 1,0xff,0x7f, 0};
  fb.platformResult=kIOReturnUnsupported;CHECK_EQ(send(all,20),kIOReturnSuccess);fb.platformResult=0;
  {bsaccel::EdrSdpRequest r;std::memcpy(&r,fb.platformArg,sizeof r);
   const uint8_t want[36]={0,4,0x20,0, 0x10,0x0d,0x55,0, 0xc0,0xd2,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0x00,0x10,0xff,0x7f, 0,0,0,0};
   CHECK(!std::memcmp(r.sdp,want,36));}
  CHECK_EQ(bsaccel::edrNitsX100(0xd2c0),60000u);CHECK_EQ(edr.fProbe->edr[0].headResult,kIOReturnUnsupported);CHECK_EQ(edr.fProbe->edr[0].count,2u);
  // Backlight valid at zero, nothing else: DB1 bit 0 only, DB0 stays 0 (dimming invalid).
  const uint8_t zero[20]={1,0,0,0, 0,0,0,0, 0,0x99, 1,0,0, 0,0x34,0x12, 0,0x11,0x22, 0};
  CHECK_EQ(send(zero,20),kIOReturnSuccess);
  {bsaccel::EdrSdpRequest r;std::memcpy(&r,fb.platformArg,sizeof r);uint8_t want[36]={0,4,0x20,0, 0,0x01};CHECK(!std::memcmp(r.sdp,want,36));}
  // Refused: a short packet, version 2, an index past the heads. The head is not called.
  const int calls=fb.platformCalls;
  CHECK_EQ(send(first,19),kIOReturnBadArgument);
  uint8_t v2[20];std::memcpy(v2,first,20);v2[0]=2;CHECK_EQ(send(v2,20),kIOReturnBadArgument);
  uint8_t idx[20];std::memcpy(idx,first,20);idx[4]=1;CHECK_EQ(send(idx,20),kIOReturnBadArgument);
  CHECK_EQ(fb.platformCalls,calls);CHECK_EQ(edr.fProbe->edrRefused,3u);CHECK_EQ(edr.fProbe->lock->held,0);
  CHECK_EQ(edr.fProbe->count,0u);edr.free();}
 return finishSuite("agdc-association");
}
