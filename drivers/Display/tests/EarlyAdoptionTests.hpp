// SPDX-License-Identifier: MIT
#pragma once
// #44: the adopt rule (EarlyAdoption.cpp) on the H4 Surface values: DisplayEarly's
// RAM block 0xf1d4000 + 0x301000 appended as GFX0 range 3, the 1024x768 GOP
// console (stride 4096) moved to phys|1. Included by HostTests.cpp.
#include "../EarlyAdoption.hpp"

namespace {
struct AdoptFixture {
    NubRange ranges[4]={{0x2014000000,0x1000000,true},{0x2000000000,0x10000000,true},
                        {0x80800000,0x200000,false},{0xf1d4000,0x301000,false}};
    AdoptInput in{};
    AdoptFixture() {
        in.early.services=1;in.early.state="redirected";in.early.step="done";
        in.early.havePhysical=in.early.haveBytes=in.early.haveIndex=true;
        in.early.physical=0xf1d4000;in.early.bytes=0x301000;in.early.index=3;
        in.haveConsole=true;
        in.console={0xf1d4000|1,4096,1024,768,32,1,0,0,0};
        in.ranges=ranges;in.rangeCount=4;
        in.bar0={0x2014000000,0x1000000};in.bar2={0x2000000000,0x10000000};
    }
    AdoptRefusal run() const { return adoptEarlyScanout(in).refusal; }
};
}
static void earlyAdoptionTests() {
    test("early_adoption.surface_h4_adopted",[]{
        AdoptFixture f;const auto out=adoptEarlyScanout(f.in);
        CHECK(out.refusal==AdoptRefusal::None && std::string(adoptRefusalName(out.refusal))=="adopted");
        CHECK(out.rangeIndex==3 && out.aperture.base==0xf1d4000 && out.aperture.length==0x301000);
        CHECK(out.scanout.base==0xf1d4000 && out.scanout.length==0x300000 && out.scanout.rowBytes==4096);
        CHECK(out.scanout.width==1024 && out.scanout.height==768 && out.scanout.depth==32);
        // The #102 contract changes nothing here: the rule reads only the redirect facts.
    });
    test("early_adoption.full_panel_block_adopted",[]{
        // DisplayEarly's 0x1519000 block holds the 2880x1920 GOP mode plus the handoff tail page.
        AdoptFixture f;f.ranges[3]={0xf1d4000,0x1519000,false};f.in.early.bytes=0x1519000;
        f.in.console={0xf1d4000|1,11520,2880,1920,32,1,0,0,0};
        auto out=adoptEarlyScanout(f.in);
        CHECK(out.refusal==AdoptRefusal::None && out.aperture.length==0x1519000 && out.scanout.length==0x1518000);
        CHECK(out.scanout.width==2880 && out.scanout.height==1920 && out.scanout.rowBytes==11520);
        // The 1024x768 block cannot hold the full-panel frame; a block one page short cannot either.
        AdoptFixture tooSmall;tooSmall.in.console={0xf1d4000|1,11520,2880,1920,32,1,0,0,0};
        CHECK(tooSmall.run()==AdoptRefusal::ConsoleExtent);
        AdoptFixture noTail;noTail.ranges[3]={0xf1d4000,0x1518000,false};noTail.in.early.bytes=0x1518000;
        noTail.in.console={0xf1d4000|1,11520,2880,1920,32,1,0,0,0};CHECK(noTail.run()==AdoptRefusal::ConsoleExtent);
    });
    test("early_adoption.registry_refusals",[]{
        auto with=[](void (*edit)(AdoptFixture &)) {AdoptFixture f;edit(f);return f.run();};
        CHECK(with([](AdoptFixture &f){f.in.framebuffers=1;})==AdoptRefusal::OtherFramebuffer);
        CHECK(with([](AdoptFixture &f){f.in.early.services=0;})==AdoptRefusal::NoEarly);
        CHECK(with([](AdoptFixture &f){f.in.early.services=2;})==AdoptRefusal::ManyEarly);
        for(const char *state:{"rolled-back","failed-retained","refused","armed","refused-display-armed",
                               "redirected ","Redirected",""})
            CHECK([&]{AdoptFixture f;f.in.early.state=state;return f.run();}()==AdoptRefusal::NotRedirected);
        CHECK(with([](AdoptFixture &f){f.in.early.state=nullptr;})==AdoptRefusal::NotRedirected);
        CHECK(with([](AdoptFixture &f){f.in.early.step="verify";})==AdoptRefusal::StepNotDone);
        CHECK(with([](AdoptFixture &f){f.in.early.step=nullptr;})==AdoptRefusal::StepNotDone);
        CHECK(with([](AdoptFixture &f){f.in.early.havePhysical=false;})==AdoptRefusal::MissingFacts);
        CHECK(with([](AdoptFixture &f){f.in.early.haveBytes=false;})==AdoptRefusal::MissingFacts);
        CHECK(with([](AdoptFixture &f){f.in.early.haveIndex=false;})==AdoptRefusal::MissingFacts);
        // Another framebuffer outranks everything: IONDRV (or a second us) is never displaced.
        CHECK(with([](AdoptFixture &f){f.in.framebuffers=1;f.in.early.services=0;f.in.haveConsole=false;})==
              AdoptRefusal::OtherFramebuffer);
    });
    test("early_adoption.fact_refusals",[]{
        auto with=[](void (*edit)(AdoptFixture &)) {AdoptFixture f;edit(f);return f.run();};
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0;})==AdoptRefusal::BadFacts);
        CHECK(with([](AdoptFixture &f){f.in.early.bytes=0;})==AdoptRefusal::BadFacts);
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0xf1d4800;})==AdoptRefusal::BadFacts);
        CHECK(with([](AdoptFixture &f){f.in.early.bytes=0x300080;})==AdoptRefusal::BadFacts);
        // Wrap at 2^64.
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0xfffffffffffff000;f.in.early.bytes=0x2000;})==
              AdoptRefusal::BadFacts);
        CHECK(with([](AdoptFixture &f){f.in.bar0={};})==AdoptRefusal::NoBars);
        CHECK(with([](AdoptFixture &f){f.in.bar2={};})==AdoptRefusal::NoBars);
        // Facts naming BAR2 (the GOP's stolen-memory aperture) or BAR0: refused before the console.
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0x2000800000;})==AdoptRefusal::FactsInBar);
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0x2013fff000;})==AdoptRefusal::FactsInBar);
        CHECK(with([](AdoptFixture &f){f.in.early.physical=0x2014800000;})==AdoptRefusal::FactsInBar);
        CHECK(with([](AdoptFixture &f){f.in.bar0={0xfffffffffffff000,0x2000};})==AdoptRefusal::FactsInBar);
    });
    test("early_adoption.console_refusals",[]{
        auto with=[](void (*edit)(AdoptFixture &)) {AdoptFixture f;edit(f);return f.run();};
        CHECK(with([](AdoptFixture &f){f.in.haveConsole=false;})==AdoptRefusal::NoConsole);
        CHECK(with([](AdoptFixture &f){f.in.console.depth=24;})==AdoptRefusal::Console);
        CHECK(with([](AdoptFixture &f){f.in.console.rotation=1;})==AdoptRefusal::Console);
        CHECK(with([](AdoptFixture &f){f.in.console.display=0;})==AdoptRefusal::Console);
        CHECK(with([](AdoptFixture &f){f.in.console.base|=2;})==AdoptRefusal::Console);
        CHECK(with([](AdoptFixture &f){f.in.console.rowBytes=2048;})==AdoptRefusal::Console);
        // rowBytes*height and base+offset past 2^64.
        CHECK(with([](AdoptFixture &f){f.in.console.rowBytes=1ULL<<40;f.in.console.height=1ULL<<30;})==
              AdoptRefusal::Console);
        CHECK(with([](AdoptFixture &f){f.in.console.base=0xfffffffffffff001;f.in.console.offset=0x2000;})==
              AdoptRefusal::Console);
        // The GOP's own console in BAR2 (no redirect happened): never adopted.
        CHECK(with([](AdoptFixture &f){f.in.console={0x2000800000|1,12288,2880,1920,32,1,0,0,0};})==
              AdoptRefusal::ConsoleInBar);
        CHECK(with([](AdoptFixture &f){f.in.console.base=0x2000800000|1;})==AdoptRefusal::ConsoleInBar);
        CHECK(with([](AdoptFixture &f){f.in.console.base=0x2014000000|1;})==AdoptRefusal::ConsoleInBar);
        // Elsewhere in RAM, or the right address reached through an offset.
        CHECK(with([](AdoptFixture &f){f.in.console.base=0xf1d5000|1;})==AdoptRefusal::ConsoleBase);
        CHECK(with([](AdoptFixture &f){f.in.console.base=0xf1d3000|1;f.in.console.offset=0x1000;})==
              AdoptRefusal::ConsoleBase);
        // A published virtual address (bit 0 clear) is not the physical block.
        CHECK(with([](AdoptFixture &f){f.in.console.base=0xffffff9000000000;})==AdoptRefusal::ConsoleBase);
        // rowBytes*height + 128 must fit: 4096*769 = 0x301000 does not.
        CHECK(with([](AdoptFixture &f){f.in.console.height=769;})==AdoptRefusal::ConsoleExtent);
        CHECK(with([](AdoptFixture &f){f.in.console.rowBytes=4224;})==AdoptRefusal::ConsoleExtent);
        // A console that states its length is still the same block.
        CHECK(with([](AdoptFixture &f){f.in.console.length=0x300000;})==AdoptRefusal::None);
        CHECK(with([](AdoptFixture &f){f.in.console.length=0x2ff000;})==AdoptRefusal::Console);
    });
    test("early_adoption.range_refusals",[]{
        auto with=[](void (*edit)(AdoptFixture &)) {AdoptFixture f;edit(f);return f.run();};
        CHECK(with([](AdoptFixture &f){f.in.early.index=4;})==AdoptRefusal::RangeIndex);
        CHECK(with([](AdoptFixture &f){f.in.early.index=(1ULL<<32)|3;})==AdoptRefusal::RangeIndex);
        CHECK(with([](AdoptFixture &f){f.in.ranges=nullptr;})==AdoptRefusal::RangeIndex);
        CHECK(with([](AdoptFixture &f){f.in.rangeCount=3;})==AdoptRefusal::RangeIndex);
        CHECK(with([](AdoptFixture &f){f.in.early.index=2;})==AdoptRefusal::RangeMismatch);
        CHECK(with([](AdoptFixture &f){f.ranges[3].length=0x300000;})==AdoptRefusal::RangeMismatch);
        CHECK(with([](AdoptFixture &f){f.ranges[3].length=0x302000;})==AdoptRefusal::RangeMismatch);
        CHECK(with([](AdoptFixture &f){f.ranges[3].physical=0xf1d3000;})==AdoptRefusal::RangeMismatch);
        CHECK(with([](AdoptFixture &f){f.ranges[3].bar=true;})==AdoptRefusal::RangeIsBar);
        CHECK(with([](AdoptFixture &f){f.ranges[2]={0xf1d5000,0x1000,false};})==AdoptRefusal::RangeOverlap);
        CHECK(with([](AdoptFixture &f){f.ranges[2]={0xf1d3000,0x2000,false};})==AdoptRefusal::RangeOverlap);
        CHECK(with([](AdoptFixture &f){f.ranges[2]={0xfffffffffffff000,0x2000,false};})==AdoptRefusal::RangeOverlap);
        // Adjacent is not overlapping.
        CHECK(with([](AdoptFixture &f){f.ranges[2]={0xf4d5000,0x1000,false};})==AdoptRefusal::None);
        CHECK(with([](AdoptFixture &f){f.ranges[2]={0xf1d3000,0x1000,false};})==AdoptRefusal::None);
    });
    test("early_adoption.refusal_names",[]{
        std::set<std::string> names;
        for(unsigned i=0;i<=unsigned(AdoptRefusal::RangeOverlap);++i) {
            const std::string name=adoptRefusalName(AdoptRefusal(i));
            CHECK(i ? name.compare(0,8,"refused-")==0 : name=="adopted");
            CHECK(name!="refused-unknown" && names.insert(name).second);
        }
        CHECK(std::string(adoptRefusalName(AdoptRefusal(200)))=="refused-unknown");
    });
}
