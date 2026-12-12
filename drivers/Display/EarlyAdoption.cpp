// SPDX-License-Identifier: MIT
#include "EarlyAdoption.hpp"

namespace BigSurfDisplay {
namespace {
// IONDRVFramebuffer::getApertureRange asks for rowBytes*height + 128 bytes
// (EarlyRedirect.hpp); DisplayEarly's 4 KiB tail covers it.
constexpr uint64_t ndrvApertureTail=128;
constexpr uint64_t pageMask=4095;
bool same(const char *a,const char *b) {
    if(!a || !b)return false;
    while(*a && *a==*b) {++a;++b;}
    return *a==*b;
}
Adoption refuse(AdoptRefusal why) {
    Adoption out;out.refusal=why;
    return out;
}
}
const char *adoptRefusalName(AdoptRefusal r) {
    switch(r) {
    case AdoptRefusal::None:return "adopted";
    case AdoptRefusal::OtherFramebuffer:return "refused-other-framebuffer";
    case AdoptRefusal::NoEarly:return "refused-no-early";
    case AdoptRefusal::ManyEarly:return "refused-many-early";
    case AdoptRefusal::NotRedirected:return "refused-not-redirected";
    case AdoptRefusal::StepNotDone:return "refused-step-not-done";
    case AdoptRefusal::MissingFacts:return "refused-missing-facts";
    case AdoptRefusal::BadFacts:return "refused-bad-facts";
    case AdoptRefusal::NoBars:return "refused-no-bars";
    case AdoptRefusal::FactsInBar:return "refused-facts-in-bar";
    case AdoptRefusal::NoConsole:return "refused-no-console";
    case AdoptRefusal::Console:return "refused-console";
    case AdoptRefusal::ConsoleInBar:return "refused-console-in-bar";
    case AdoptRefusal::ConsoleBase:return "refused-console-base";
    case AdoptRefusal::ConsoleExtent:return "refused-console-extent";
    case AdoptRefusal::RangeIndex:return "refused-range-index";
    case AdoptRefusal::RangeMismatch:return "refused-range-mismatch";
    case AdoptRefusal::RangeIsBar:return "refused-range-is-bar";
    case AdoptRefusal::RangeOverlap:return "refused-range-overlap";
    }
    return "refused-unknown";
}
Adoption adoptEarlyScanout(const AdoptInput &in) {
    if(in.framebuffers)return refuse(AdoptRefusal::OtherFramebuffer);
    const auto &e=in.early;
    if(!e.services)return refuse(AdoptRefusal::NoEarly);
    if(e.services>1)return refuse(AdoptRefusal::ManyEarly);
    if(!same(e.state,"redirected"))return refuse(AdoptRefusal::NotRedirected);
    if(!same(e.step,"done"))return refuse(AdoptRefusal::StepNotDone);
    if(!e.havePhysical || !e.haveBytes || !e.haveIndex)return refuse(AdoptRefusal::MissingFacts);
    uint64_t end=0;
    if(!e.physical || !e.bytes || ((e.physical|e.bytes)&pageMask) || !add(e.physical,e.bytes,end))
        return refuse(AdoptRefusal::BadFacts);
    const Range aperture{e.physical,e.bytes};
    if(!in.bar0.length || !in.bar2.length)return refuse(AdoptRefusal::NoBars);
    if(overlaps(aperture,in.bar0) || overlaps(aperture,in.bar2))return refuse(AdoptRefusal::FactsInBar);
    if(!in.haveConsole)return refuse(AdoptRefusal::NoConsole);
    Scanout scanout{};
    if(normalizeConsoleVideo(in.console,scanout)!=Status::Ok ||
       validateScanoutGeometry(scanout)!=Status::Ok)return refuse(AdoptRefusal::Console);
    // A console still on the GOP's BAR2 (or anywhere in BAR0) is never adopted.
    const Range console{scanout.base,scanout.length};
    if(overlaps(console,in.bar0) || overlaps(console,in.bar2))return refuse(AdoptRefusal::ConsoleInBar);
    if((in.console.base&~uint64_t(3))!=e.physical || scanout.base!=e.physical)
        return refuse(AdoptRefusal::ConsoleBase);
    uint64_t needed=0;
    if(!add(scanout.length,ndrvApertureTail,needed) || needed>e.bytes)return refuse(AdoptRefusal::ConsoleExtent);
    if(!in.ranges || e.index>=in.rangeCount)return refuse(AdoptRefusal::RangeIndex);
    const auto index=unsigned(e.index);
    const auto &r=in.ranges[index];
    if(r.physical!=e.physical || r.length!=e.bytes)return refuse(AdoptRefusal::RangeMismatch);
    if(r.bar)return refuse(AdoptRefusal::RangeIsBar);
    for(unsigned i=0;i<in.rangeCount;++i)
        if(i!=index && overlaps({in.ranges[i].physical,in.ranges[i].length},aperture))
            return refuse(AdoptRefusal::RangeOverlap);
    Adoption out;
    out.scanout=scanout;out.rangeIndex=index;out.aperture=aperture;
    return out;
}
}
