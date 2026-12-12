// SPDX-License-Identifier: MIT
#pragma once
// #36 R2-B: the order, refusals and rollback of the early redirect
// (EarlyRedirect.cpp, the production sequence BigSurfDisplayEarly runs), the
// IOBootNDRV range rule, the boot-arg gate, and RamHandoff's contiguous
// layout on the existing HandoffFixture fakes. Included by HostTests.cpp.
#include "../EarlyRedirect.hpp"

struct FakeRedirect final : RedirectPorts {
    std::vector<std::string> calls;
    std::map<std::string,Status> fail;
    bool attempted=false;
    Status hit(const char *name) {
        calls.push_back(name);
        auto found=fail.find(name);
        return found==fail.end()?Status::Ok:found->second;
    }
    Status prepare() override { return hit("prepare"); }
    Status flip() override { return hit("flip"); }
    bool flipAttempted() const override { return attempted; }
    Status flipBack() override { return hit("flip-back"); }
    Status addDeviceRange() override { return hit("add-range"); }
    Status removeDeviceRange() override { return hit("remove-range"); }
    Status redirectConsole() override { return hit("redirect-console"); }
    Status restoreConsole() override { return hit("restore-console"); }
    Status verify() override { return hit("verify"); }
    Status release() override { return hit("release"); }
};
using Calls=std::vector<std::string>;
static void earlyRedirectTests() {
    test("early_redirect.success_order",[]{
        FakeRedirect ports;const auto out=runEarlyRedirect(ports);
        CHECK(out.state==RedirectState::Redirected && out.failed==RedirectStep::None && out.status==Status::Ok);
        CHECK(ports.calls==Calls({"prepare","flip","add-range","redirect-console","verify"}));
        CHECK(std::string(redirectStateName(out.state))=="redirected");
    });
    test("early_redirect.prepare_failure_refuses_and_releases",[]{
        FakeRedirect ports;ports.fail["prepare"]=Status::Ownership;const auto out=runEarlyRedirect(ports);
        CHECK(out.state==RedirectState::Refused && out.failed==RedirectStep::Prepare && out.status==Status::Ownership);
        CHECK(ports.calls==Calls({"prepare","release"}));
        FakeRedirect stuck;stuck.fail["prepare"]=Status::IO;stuck.fail["release"]=Status::Busy;
        const auto kept=runEarlyRedirect(stuck);
        CHECK(kept.state==RedirectState::Retained && kept.rollback==Status::Busy);
    });
    test("early_redirect.flip_failure_before_any_write_refuses",[]{
        FakeRedirect ports;ports.fail["flip"]=Status::NotReady;const auto out=runEarlyRedirect(ports);
        CHECK(out.state==RedirectState::Refused && out.failed==RedirectStep::Flip);
        CHECK(ports.calls==Calls({"prepare","flip","release"}));
    });
    test("early_redirect.ambiguous_flip_flips_back_or_retains_everything",[]{
        // #44: a PLANE_SURF write that may have landed is flipped back
        // (InitialRamScanout::revertFlip) and released; the console and the
        // device ranges never moved. A failed flip-back keeps everything.
        for(Status flip:{Status::Timeout,Status::Busy}) {
            FakeRedirect ports;ports.fail["flip"]=flip;ports.attempted=true;
            const auto out=runEarlyRedirect(ports);
            CHECK(out.state==RedirectState::RolledBack && out.failed==RedirectStep::Flip && out.status==flip);
            CHECK(out.rollback==Status::Ok && ports.calls==Calls({"prepare","flip","flip-back","release"}));
        }
        FakeRedirect stuck;stuck.fail["flip"]=Status::Busy;stuck.fail["flip-back"]=Status::Busy;stuck.attempted=true;
        const auto kept=runEarlyRedirect(stuck);
        CHECK(kept.state==RedirectState::Retained && kept.failed==RedirectStep::Flip && kept.status==Status::Busy);
        CHECK(kept.rollback==Status::Busy && stuck.calls==Calls({"prepare","flip","flip-back"}));
    });
    test("early_redirect.after_flip_failures_roll_back_in_reverse",[]{
        struct Case { const char *step; RedirectStep expected; Calls calls; };
        const Case cases[]={
            {"add-range",RedirectStep::DeviceMemory,{"prepare","flip","add-range","remove-range","flip-back","release"}},
            {"redirect-console",RedirectStep::Console,{"prepare","flip","add-range","redirect-console",
                "restore-console","remove-range","flip-back","release"}},
            {"verify",RedirectStep::Verify,{"prepare","flip","add-range","redirect-console","verify",
                "restore-console","remove-range","flip-back","release"}}};
        for(const auto &c:cases) {
            FakeRedirect ports;ports.fail[c.step]=Status::Ownership;const auto out=runEarlyRedirect(ports);
            CHECK(out.state==RedirectState::RolledBack && out.failed==c.expected && out.status==Status::Ownership);
            CHECK(out.rollback==Status::Ok && ports.calls==c.calls);
        }
    });
    test("early_redirect.failed_undo_stops_and_retains",[]{
        // Each undo step failing: nothing after it runs (the RAM may still be in use).
        const char *undo[]={"restore-console","remove-range","flip-back","release"};
        for(unsigned i=0;i<4;++i) {
            FakeRedirect ports;ports.fail["verify"]=Status::Ownership;ports.fail[undo[i]]=Status::IO;
            const auto out=runEarlyRedirect(ports);
            CHECK(out.state==RedirectState::Retained && out.failed==RedirectStep::Verify && out.rollback==Status::IO);
            CHECK(ports.calls.back()==undo[i]);
            CHECK(ports.calls.size()==5+i+1);
        }
    });
    test("early_redirect.gate_refusals",[]{
        EarlyArgs armed{};armed.ram=3;armed.windowGiven=true;armed.windowBase=0x1000000;armed.windowBytes=0x1000000;
        CHECK(earlyRedirectRefusal(armed)==nullptr);
        auto with=[&](void (*edit)(EarlyArgs &)) {EarlyArgs a=armed;edit(a);
            const char *r=earlyRedirectRefusal(a);return std::string(r?r:"armed");};
        CHECK(with([](EarlyArgs &a){a.ram=0;})=="refused-not-armed");
        CHECK(with([](EarlyArgs &a){a.ram=1;})=="refused-not-armed");
        CHECK(with([](EarlyArgs &a){a.verbose=true;})=="refused-verbose");
        CHECK(with([](EarlyArgs &a){a.display=1;})=="refused-display-armed");
        CHECK(with([](EarlyArgs &a){a.xe=1;})=="refused-bigsurfxe-armed");
        CHECK(with([](EarlyArgs &a){a.gpuTest=2;})=="refused-conflicting-mode");
        CHECK(with([](EarlyArgs &a){a.probe=1;})=="refused-conflicting-mode");
        CHECK(with([](EarlyArgs &a){a.xeLoaded=true;})=="refused-bigsurfxe-loaded");
        CHECK(with([](EarlyArgs &a){a.windowGiven=false;})=="refused-window");
        CHECK(with([](EarlyArgs &a){a.windowBase=0x1000800;})=="refused-window");
        CHECK(with([](EarlyArgs &a){a.windowBase=0x400000;})=="refused-window");
        CHECK(with([](EarlyArgs &a){a.windowBytes=0x20000000;})=="refused-window");
        CHECK(with([](EarlyArgs &a){a.windowBase=0xfed00000;a.windowBytes=0x200000;})=="refused-window");
    });
    test("early_redirect.xe_contract_matrix",[]{
        // #102: bigsurfxe / a loaded BigSurfXe x bigsurf-ram-xe. Only exactly 1 admits.
        EarlyArgs armed{};armed.ram=3;armed.windowGiven=true;armed.windowBase=0x1000000;armed.windowBytes=0x1000000;
        struct Case { int xe; bool loaded; int contract; const char *expected; };
        const Case cases[]={
            {0,false,0,"armed"},{0,false,1,"armed"},{0,false,2,"armed"},
            {1,false,0,"refused-bigsurfxe-armed"},{1,false,1,"armed"},{1,false,2,"refused-bigsurfxe-armed"},
            {2,false,1,"armed"},
            {0,true,0,"refused-bigsurfxe-loaded"},{0,true,1,"armed"},{0,true,2,"refused-bigsurfxe-loaded"},
            {1,true,0,"refused-bigsurfxe-armed"},{1,true,1,"armed"}};
        for(const auto &c:cases) {
            EarlyArgs a=armed;a.xe=c.xe;a.xeLoaded=c.loaded;a.xeContract=c.contract;
            const char *r=earlyRedirectRefusal(a);
            CHECK(std::string(r?r:"armed")==c.expected);
        }
        // The contract never waives the other refusals.
        auto with=[&](void (*edit)(EarlyArgs &)) {EarlyArgs a=armed;a.xe=1;a.xeLoaded=true;a.xeContract=1;edit(a);
            const char *r=earlyRedirectRefusal(a);return std::string(r?r:"armed");};
        CHECK(with([](EarlyArgs &a){a.ram=0;})=="refused-not-armed");
        CHECK(with([](EarlyArgs &a){a.verbose=true;})=="refused-verbose");
        CHECK(with([](EarlyArgs &a){a.display=1;})=="refused-display-armed");
        CHECK(with([](EarlyArgs &a){a.gpuTest=2;})=="refused-conflicting-mode");
        CHECK(with([](EarlyArgs &a){a.probe=1;})=="refused-conflicting-mode");
        CHECK(with([](EarlyArgs &a){a.windowGiven=false;})=="refused-window");
    });
    test("early_redirect.display_token_matrix",[]{
        // #44: bigsurf-display x bigsurf-ram-xe. 0 and 2 (the adopt token) proceed,
        // everything else refuses, with or without the #102 contract.
        EarlyArgs armed{};armed.ram=3;armed.windowGiven=true;armed.windowBase=0x1000000;armed.windowBytes=0x1000000;
        struct Case { int display; int contract; const char *expected; };
        const Case cases[]={
            {0,0,"armed"},{1,0,"refused-display-armed"},{2,0,"armed"},{3,0,"refused-display-armed"},
            {-1,0,"refused-display-armed"},
            {0,1,"armed"},{1,1,"refused-display-armed"},{2,1,"armed"},{3,1,"refused-display-armed"}};
        for(const auto &c:cases) {
            EarlyArgs a=armed;a.display=c.display;a.xeContract=c.contract;
            if(c.contract){a.xe=1;a.xeLoaded=true;}
            const char *r=earlyRedirectRefusal(a);
            CHECK(std::string(r?r:"armed")==c.expected);
        }
        // The token never waives another refusal.
        auto with=[&](void (*edit)(EarlyArgs &)) {EarlyArgs a=armed;a.display=2;edit(a);
            const char *r=earlyRedirectRefusal(a);return std::string(r?r:"armed");};
        CHECK(with([](EarlyArgs &a){a.ram=0;})=="refused-not-armed");
        CHECK(with([](EarlyArgs &a){a.verbose=true;})=="refused-verbose");
        CHECK(with([](EarlyArgs &a){a.xe=1;})=="refused-bigsurfxe-armed");
        CHECK(with([](EarlyArgs &a){a.xeLoaded=true;})=="refused-bigsurfxe-loaded");
        CHECK(with([](EarlyArgs &a){a.probe=1;})=="refused-conflicting-mode");
        CHECK(with([](EarlyArgs &a){a.windowGiven=false;})=="refused-window");
    });
    test("early_redirect.window_fits_the_console_frame",[]{
        // #46: the H4 console (1024x768, stride 4096) and the native GOP mode
        // (2880x1920, stride 11520, GOPInfo 0x1518000 bytes), both at phys|1.
        const ConsoleVideo small{0xf1d4000|1,4096,1024,768,32,1,0,0,0};
        const ConsoleVideo native{0x2000800000,11520,2880,1920,32,1,0,0x1518000,0};
        CHECK(earlyScanoutBytes(small)==0x301000 && earlyScanoutBytes(native)==0x1519000);
        CHECK(earlyWindowRefusal(small,0x1000000)==nullptr);        // H5's window, unchanged
        CHECK(earlyWindowRefusal(small,0x301000)==nullptr && earlyWindowRefusal(small,0x300000));
        CHECK(std::string(earlyWindowRefusal(native,0x1000000))=="refused-window-small");
        CHECK(std::string(earlyWindowRefusal(native,0x1518000))=="refused-window-small"); // no tail page
        CHECK(earlyWindowRefusal(native,0x1519000)==nullptr && earlyWindowRefusal(native,0x2000000)==nullptr);
        // A console that does not normalize is prepare's refusal, not this one.
        auto rotated=native;rotated.rotation=1;CHECK(!earlyScanoutBytes(rotated) && !earlyWindowRefusal(rotated,0));
        auto deep=native;deep.depth=24;CHECK(!earlyScanoutBytes(deep));
        auto wide=native;wide.rowBytes=UINT64_MAX/2;CHECK(!earlyScanoutBytes(wide));
        // The coordinator's #46 window passes the boot-arg gate as the 1024x768 one did.
        EarlyArgs a{};a.ram=3;a.windowGiven=true;a.windowBase=0x1000000;a.windowBytes=0x2000000;
        CHECK(earlyRedirectRefusal(a)==nullptr);
        a.display=2;a.xe=1;a.xeLoaded=true;a.xeContract=1;CHECK(earlyRedirectRefusal(a)==nullptr);
    });
    test("ram_handoff.contiguous_layout_sizes_the_native_frame",[]{
        // #46: 2880x1920 at stride 11520 from a model GOP surface below lnlGgttEnd.
        HandoffFixture f;auto &m=ApertureTest::model();
        const Scanout native{0x2000800000,0x1518000,11520,2880,1920,32,PixelFormat::XRGB8888};
        m.physical=native.base;auto firmware=new IOBufferMemoryDescriptor(0x1518000);auto source=firmware->map(kIOMapAnywhere);
        m.physical=0;m.bufferPhysical=0x123400000;m.bufferContiguous=UINT64_MAX;
        RamHandoff handoff{f.controller,RamLayout{true,earlyTailBytes}};
        IS(handoff.prepare(native,0xfd800000,source),Ok);
        CHECK(f.controller.lastContiguous && f.controller.bytes==0x1519000 && handoff.allocationBytes()==0x1519000);
        CHECK(handoff.physicalBase()==0x123400000);
        IS(handoff.close(),Ok);
        // The GOP surface must end inside the GGTT VA (4 GiB), not below GUC_GGTT_TOP
        // (#46: the 1024x768 surface 0xfea00000 holds the native frame up to 0xfff18000).
        RamHandoff high{f.controller,RamLayout{true,earlyTailBytes}};
        IS(high.prepare(native,0xfea00000,source),Ok);IS(high.close(),Ok);
        RamHandoff beyond{f.controller,RamLayout{true,earlyTailBytes}};
        IS(beyond.prepare(native,0xfee00000,source),Ownership);IS(beyond.close(),Ok);
        source->release();firmware->release();
    });
    test("early_redirect.iobootndrv_range_rule",[]{
        // The Surface's GFX0 ranges (LOAD-ROUTE: BAR0 16 MiB, BAR2 256 MiB,
        // 2 MiB @ 0x80800000) plus the appended RAM block (3 MiB + 4 KiB).
        const NdrvRange ranges[]={{0x2014000000,0x1000000},{0x2000000000,0x10000000},{0x80800000,0x200000},
                                  {0x123400000,0x301000}};
        CHECK(bootNdrvRange(0x2000800000,4096,768,ranges,3)==1);   // the GOP console in BAR2
        CHECK(bootNdrvRange(0x123400000,4096,768,ranges,3)==-1);   // RAM without the appended range: IONDRV fails
        CHECK(bootNdrvRange(0x123400000|1,4096,768,ranges,4)==3);  // bit 0 (physical) is masked, as ~3
        CHECK(bootNdrvRange(0x123400000+0x2000,4096,768,ranges,4)==-1); // frame past the range end
        CHECK(bootNdrvRange(0x123400000,4096,768,ranges,0)==-1 && bootNdrvRange(0x123400000,4096,768,nullptr,4)==-1);
        CHECK(bootNdrvRange(0x123400000,UINT64_MAX,2,ranges,4)==-1); // overflowing frame length
        const NdrvRange overlap[]={{0x123000000,0x800000},{0x123400000,0x301000}};
        CHECK(bootNdrvRange(0x123400000,4096,768,overlap,2)==0);   // first range holding it wins
        // #46: the native console in its 0x1519000 block; IONDRV's +128 aperture fits the tail.
        const NdrvRange native[]={{0x2014000000,0x1000000},{0x2000000000,0x10000000},{0x80800000,0x200000},
                                  {0x123400000,0x1519000}};
        CHECK(bootNdrvRange(0x123400000|1,11520,1920,native,4)==3);
        CHECK(bootNdrvRange(0x123400000+0x2000,11520,1920,native,4)==-1);
    });
    test("ram_handoff.contiguous_layout_allocates_tail_and_reports_physical",[]{
        HandoffFixture f;auto &m=ApertureTest::model();
        m.bufferPhysical=0x123400000;m.bufferContiguous=UINT64_MAX;
        RamHandoff handoff{f.controller,RamLayout{true,4096}};
        IS(handoff.prepare(f.geometry,0x800000,f.source),Ok);
        CHECK(f.controller.lastContiguous && f.controller.bytes==8192); // 512 B frame + 4 KiB tail, rounded
        CHECK(handoff.physicalBase()==0x123400000 && handoff.allocationBytes()==8192);
        IS(handoff.close(),Ok);CHECK(!handoff.physicalBase() && !f.controller.memory);
    });
    test("ram_handoff.contiguous_layout_refuses_a_split_or_missing_run",[]{
        const uint64_t runs[][2]={{0x123400000,4096},{0,UINT64_MAX},{0x123400800,UINT64_MAX}};
        for(const auto &run:runs) {
            HandoffFixture f;auto &m=ApertureTest::model();m.bufferPhysical=run[0];m.bufferContiguous=run[1];
            RamHandoff handoff{f.controller,RamLayout{true,4096}};
            IS(handoff.prepare(f.geometry,0x800000,f.source),Ownership);CHECK(!handoff.physicalBase());
            IS(handoff.close(),Ok);CHECK(!f.controller.memory);
        }
        HandoffFixture f;RamHandoff handoff{f.controller,RamLayout{true,65537}};
        IS(handoff.prepare(f.geometry,0x800000,f.source),Invalid);CHECK(f.controller.calls.empty());
    });
    test("ram_handoff.default_layout_is_unchanged",[]{
        HandoffFixture f;IS(f.prepare(),Ok);
        CHECK(!f.controller.lastContiguous && f.controller.bytes==4096 && !f.handoff.physicalBase());
        IS(f.handoff.close(),Ok);
    });
}
