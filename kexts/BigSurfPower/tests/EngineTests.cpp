// SPDX-License-Identifier: GPL-2.0-or-later
#include "../Engine.hpp"
#include "../Boost.hpp"
#include "../HFI.hpp"
#include "../OffCore.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
using namespace bsp;
using engine::Mode;
// Synthetic HWP capability words. Keep the highest and guaranteed limits distinct
// so both the thermal cap and the ordinary performance ceiling are observable.
constexpr uint64_t CapsP=0x010c1937, CapsE=0x01081523, PostEnable=0x80006001;
struct IO {
    uint64_t enable=0,interrupt=0x5,request=PostEnable,caps=CapsP,requestWriteXor=0;
    unsigned reads=0,writes=0,failReadAt=0,failWriteAt=0;uint32_t order[8]={};unsigned n=0;
    bool write(uint32_t m,uint64_t v) {
        ++writes;if(n<8)order[n++]=m;if(writes==failWriteAt)return false;
        if(m==Enable)enable|=v;else if(m==Interrupt)interrupt=v;else{assert(m==Request);request=v^requestWriteXor;}
        return true;
    }
    bool read(uint32_t m,uint64_t &v) {
        ++reads;if(reads==failReadAt)return false;
        assert(m==Enable||m==Capabilities||m==Request);
        if(m!=Enable && !(enable&1))return false; // Lunar Lake faults before the enable
        v=m==Enable?enable:m==Capabilities?caps:request;return true;
    }
};
struct Machine {
    CPU cpus[MaxCPUs] {};IO io[8] {};
    Machine() {
        for(unsigned i=0;i<8;++i) {
            auto &c=cpus[i];c.seen=c.valid=true;c.type=i<4?0x40:0x20;c.apic=i*2;c.signature=0xb06d1;
            c.features=(1U<<7)|(1U<<8)|(1U<<10);io[i].caps=i<4?CapsP:CapsE;
        }
    }
    bool start(const Options &o) {
        for(unsigned i=0;i<8;++i){apply(cpus[i],io[i],o);if(!cpus[i].applied)return false;}
        return true;
    }
    void commit(engine::Engine &e) {
        for(unsigned i=0;i<8;++i)engine::commit(e.cpu[i],cpus[i],io[i],engine::row(e,cpus[i]),e.cap.capped);
    }
    // The kext's engineCommit: commit rendezvous, then on failure the static rendezvous.
    bool commitAll(engine::Engine &e,uint64_t now) {
        commit(e);
        if(engine::finish(e,cpus,now))return true;
        for(unsigned i=0;i<8;++i)engine::commitStatic(e.cpu[i],cpus[i],io[i]);
        return false;
    }
};
Options parse(const char *s) {Options o;bool ok=parseOptions(s,o);assert(ok);return o;}
// Package-scope MSRs. The status double implements the RW0C update handshake and
// records every transaction so an idle tick cannot grow another package MSR read.
struct HfiIO {
    uint64_t ptr {}, config {}, intr {}, status {}, ack {};
    unsigned reads {}, writes {};
    uint32_t writeOrder[48] {};
    bool rejectAck {}, rejectPointer {}, rejectConfig {}, failReadback {};
    bool firstReady {}, earlyClear {};
    unsigned initAfter {}, finishAfter {};
    void elapsed() {
        if (config && initAfter && !--initAfter) { status |= hfi::Updated; firstReady = true; }
        if (!config && finishAfter && !--finishAfter) status |= hfi::Updated;
    }
    bool read(uint32_t msr, uint64_t &value) {
        ++reads;
        switch (msr) {
        case hfi::Pointer: if (failReadback && config) return false; value = ptr; break;
        case hfi::Config: value = config; break;
        case hfi::Interrupt: value = intr; break;
        case hfi::Status: value = status; break;
        default: assert(false);
        }
        return true;
    }
    bool write(uint32_t msr, uint64_t value) {
        assert(writes < 48);
        writeOrder[writes++] = msr;
        switch (msr) {
        case hfi::Pointer: if (rejectPointer) return false; ptr = value; break;
        case hfi::Config:
            if (rejectConfig) return false;
            if (!(value & 1) && !firstReady) earlyClear = true;
            config = value;
            break;
        case hfi::Status:
            ack = value;
            if (rejectAck) return false;
            status &= value;
            break;
        default: assert(false);
        }
        return true;
    }
};

void hardwareFeedback() {
    engine::Boot boot;
    engine::Config config;
    CHECK(engine::configure(boot, config) && !config.hfi && !config.link);
    boot.hfi = 1;
    CHECK(engine::configure(boot, config) && config.hfi && config.link);
    boot.engineSet = true;
    CHECK(!engine::configure(boot, config));

    CPU cpu[hfi::CPUs] {};
    // One package, two pages, with sparse, reversed row indices on the second page.
    for (unsigned i = 0; i < hfi::CPUs; ++i) {
        cpu[i].seen = true;
        cpu[i].features = (1u << 19) | (1u << 6) | (1u << 24);
        cpu[i].hfiLeaf = ((900 - i * 3) << 16) | 0x103;
    }
    hfi::Layout layout;
    CHECK(hfi::layout(cpu, layout) && layout.bytes == 8192 && layout.efficiency);
    CHECK(layout.ack == 0x2000aaa && layout.offset[7] == 16 + 879 * 8);

    HfiIO io;
    hfi::Registers regs;
    const uint64_t physical = 0x12345000;
    io.intr = hfi::Notify;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "in_use") && io.writes == 0);
    io.intr = 0;
    io.ptr = 0x54321001;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "in_use") && io.writes == 0);
    io.ptr = 0;
    io.rejectPointer = true;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "msr_write_failed") && !regs.programmed);
    io.rejectPointer = false;
    io.rejectConfig = true;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "msr_write_failed") && regs.programmed);
    io.rejectConfig = false;
    io.writes = io.reads = 0;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "active") && regs.enabledByUs);
    CHECK(io.writes == 2 && io.writeOrder[0] == hfi::Pointer && io.writeOrder[1] == hfi::Config);
    CHECK(io.reads == 6 && regs.ptr == physical + 1 && regs.config == 1);

    alignas(8) uint64_t tableWords[8192 / 8] {};
    auto *table = reinterpret_cast<uint8_t *>(tableWords);
    tableWords[0] = 99;
    for (unsigned i = 0; i < hfi::CPUs; ++i) {
        unsigned offset = 16 + (900 - i * 3) * 8;
        table[offset] = uint8_t(200 - i * 10);
        table[offset + 1] = uint8_t(15 + i);
    }
    Link link {};
    hfi::Feedback feedback;
    CHECK(hfi::poll(layout, feedback, link, nullptr, 0, io) == hfi::Event::Idle && io.reads == 6 && io.writes == 2);
    io.firstReady = true;
    io.status = hfi::Updated | (1u << 25) | (1u << 11);
    CHECK(hfi::poll(layout, feedback, link, table, io.status, io) == hfi::Event::Changed);
    CHECK(io.ack == 0x2000aaa && io.status == ((1u << 25) | (1u << 11)) && io.writes == 3);
    for (unsigned i = 0; i < hfi::CPUs; ++i)
        CHECK(link.hfiPerf[i] == 200 - i * 10 && link.hfiEff[i] == 15 + i);
    // An acknowledged duplicate leaves every published byte alone.
    table[layout.offset[2]] = 0;
    CHECK(hfi::poll(layout, feedback, link, table, hfi::Updated, io) == hfi::Event::Duplicate);
    CHECK(feedback.updates == 1 && feedback.acks == 2 && link.hfiPerf[2] == 180 && link.hfiUnusable == 0);
    tableWords[0] = 100;
    CHECK(hfi::poll(layout, feedback, link, table, hfi::Updated, io) == hfi::Event::Changed && link.hfiUnusable == 4);
    io.rejectAck = true;
    CHECK(hfi::poll(layout, feedback, link, table, hfi::Updated, io) == hfi::Event::AckFault && link.hfiUnusable == 0);
    CHECK(feedback.ackFaults == 1 && feedback.acks == 3 && feedback.parkedUpdates == 1);
    io.rejectAck = false;

    // Suspend arrives with an ordinary table held. The disable notification is
    // delayed three microseconds and both acknowledgements preserve other logs.
    io.status |= hfi::Updated;
    ++tableWords[0];
    io.finishAfter = 3;
    unsigned delays = 0;
    auto delay = [&] { ++delays; io.elapsed(); };
    CHECK(hfi::disable(io, regs, feedback, layout.ack, tableWords, [] {}, delay));
    CHECK(!regs.enabledByUs && regs.config == 0 && io.config == 0 && io.ptr == physical + 1);
    CHECK(delays == 3 && io.status == ((1u << 25) | (1u << 11)));

    // A fresh enable notification can carry the same timestamp as the last
    // published row. A late status from the old epoch is drained before enable.
    io.status |= hfi::Updated;
    CHECK(!strcmp(hfi::enable(io, physical, regs, layout.ack), "active") && !(io.status & hfi::Updated));
    feedback.initialized = false;
    tableWords[0] = feedback.timestamp;
    io.status |= hfi::Updated;
    CHECK(hfi::poll(layout, feedback, link, table, io.status, io) == hfi::Event::Changed && link.hfiUnusable == 4);
    // Some packages never post disable completion (Linux hfi_disable).
    delays = 0;
    CHECK(!hfi::disable(io, regs, feedback, layout.ack, tableWords, [] {}, delay));
    CHECK(delays == 2000 && !regs.enabledByUs && regs.config == 0);

    // A readback fault can request rollback before the first tick. The initial
    // and final notifications arrive at different times and must both be consumed.
    HfiIO slow;
    hfi::Registers slowRegs;
    hfi::Feedback fresh;
    slow.failReadback = true;
    CHECK(!strcmp(hfi::enable(slow, physical, slowRegs, layout.ack), "readback_failed"));
    CHECK(slowRegs.programmed && slowRegs.enabledByUs);
    slow.initAfter = 4;
    slow.finishAfter = 2;
    unsigned slept = 0;
    delays = 0;
    CHECK(hfi::disable(slow, slowRegs, fresh, layout.ack, tableWords,
                       [&] { ++slept; slow.elapsed(); }, [&] { ++delays; slow.elapsed(); }));
    CHECK(!slow.earlyClear && slept == 4 && delays == 2 && !(slow.status & hfi::Updated));
    slow.failReadback = false;
    slow.firstReady = false;
    fresh.initialized = false;
    CHECK(!strcmp(hfi::enable(slow, physical, slowRegs, layout.ack), "active"));
    slept = 0;
    CHECK(!hfi::disable(slow, slowRegs, fresh, layout.ack, tableWords, [&] { ++slept; }, [] {}));
    CHECK(slept == 5000 && slowRegs.enabledByUs && slow.config == 1 && !slow.earlyClear);
    // Hardware publishes a new table in the narrow window following a drain.
    // The resulting status must not authorize another enable.
    slow.firstReady = true;
    slow.status |= hfi::Updated;
    CHECK(!hfi::disable(slow, slowRegs, fresh, layout.ack, tableWords, [] {}, [&] {
        ++tableWords[0];
        slow.status |= hfi::Updated;
    }));
    CHECK(!slowRegs.enabledByUs && !(slow.status & hfi::Updated));

    for (auto &c : cpu) {
        c.features &= ~(1u << 24);
        c.hfiLeaf &= ~2u;
    }
    CHECK(hfi::layout(cpu, layout) && !layout.efficiency && layout.ack == 0xaaa);
    ++tableWords[0];
    CHECK(hfi::poll(layout, feedback, link, table, hfi::Updated, io) == hfi::Event::Changed && link.hfiEff[2] == 0);
    cpu[2].hfiLeaf = 0xffff0101;
    CHECK(!hfi::layout(cpu, layout));
}
int main() {
    hardwareFeedback();
    // Boot grammar: cap keys, release below trip (rejected otherwise), 0 = off, turbo tracking.
    {Options o;CHECK(!parseOptions("capc=80",o));CHECK(parseOptions("capc=80,capr=70",o)&&o.capTrip==80&&o.capRelease==70&&o.capSpecified&&!o.hwpSpecified);
     CHECK(!parseOptions("capr=95",o));CHECK(parseOptions("capc=0",o)&&o.capTrip==0);CHECK(parseOptions("capr=0",o));
     CHECK(!parseOptions("capc=126,capr=85",o));CHECK(!parseOptions("capc=90,capr=90",o));CHECK(!parseOptions("capc=90,capc=91",o));
     CHECK(!parseOptions("capd=90",o));CHECK(!parseOptions("cap=90",o));
     o=parse("turbo=1,pepp=0,eepp=0");CHECK(o.turboSpecified&&o.capTrip==95&&o.capRelease==85&&!o.capSpecified);
     CHECK(validCap(95,85)&&!validCap(85,85)&&validCap(0,0)&&validCap(40,0)&&!validCap(126,0)&&!validCap(0,126));}
    {Mode m;CHECK(engine::parseMode("balanced",8,m,false)&&m==Mode::Balanced);CHECK(engine::parseMode("saver\n",6,m,false)&&m==Mode::Saver);
     CHECK(engine::parseMode("performance",12,m,false)&&m==Mode::Performance);CHECK(!engine::parseMode("auto",4,m,false));
     CHECK(engine::parseMode("auto",4,m,true)&&m==Mode::Performance);CHECK(!engine::parseMode("perf",4,m,true));}
    // The static performance policy preserves the interrupt register.
    const Options performanceOptions=parse("turbo=1,pepp=0,eepp=0");
    {Machine m;CHECK(m.start(performanceOptions));auto &io=m.io[0];const auto request=io.request;
     const auto writes=io.writes;uint64_t caps=0;
     CHECK(engine::retainedRequest(io,request,caps)&&caps==CapsP&&io.writes==writes);
     io.request^=1ULL<<24;
     CHECK(!engine::retainedRequest(io,request,caps)&&io.writes==writes);
     io.request=request;io.enable=0;
     CHECK(!engine::retainedRequest(io,request,caps)&&io.writes==writes);
     io.enable=1;io.caps=CapsE;
     CHECK(!engine::retainedRequest(io,request,caps)&&io.writes==writes);}
    {Machine m;CHECK(m.start(performanceOptions));
     for(unsigned i=0;i<8;++i){CHECK(m.cpus[i].readback==(i<4?0x3701u:0x2301u));CHECK(m.io[i].interrupt==5);CHECK(m.io[i].order[0]==Enable);}}
    // With the engine: the same startup request from the same tokens and from no tokens (default
    // maximum = highest, EPP 0); IA32_HWP_INTERRUPT cleared before IA32_PM_ENABLE.
    for(const Options &o:{engine::startupOptions(performanceOptions),engine::startupOptions(Options{})}) {
        Machine m;CHECK(m.start(o));
        for(unsigned i=0;i<8;++i){CHECK(m.cpus[i].readback==(i<4?0x3701u:0x2301u));CHECK(m.io[i].interrupt==0);
            CHECK(m.io[i].order[0]==Interrupt&&m.io[i].order[1]==Enable);}
    }
    {Machine m;m.cpus[0].features&=~(1U<<8);CHECK(m.start(engine::startupOptions(Options{})));CHECK(m.io[0].interrupt==5&&m.io[1].interrupt==0);}
    // Check the default performance mode and explicit policy overrides.
    {auto engineRow=[](const engine::Config &c) {
         Machine m;if(!m.start(c.options))return false;
         for(unsigned i=0;i<8;++i)if(m.cpus[i].readback!=(i<4?0x3701u:0x2301u) || m.io[i].interrupt!=0)return false;
         return c.engine&&c.hwp&&c.mode==Mode::Performance;
     };
     engine::Boot b;engine::Config c;
     CHECK(engine::configure(b,c)&&engineRow(c)&&!c.link&&!c.boost&&c.options.capTrip==95&&c.options.capRelease==85);
     b.engineSet=b.linkSet=b.boostSet=true;b.engine=b.link=b.boost=1;b.telemetry=true;b.policy="sample=100";
     CHECK(engine::configure(b,c)&&engineRow(c)&&c.link&&c.boost&&c.options.sampleMS==100);
     b=engine::Boot{};b.hwp=true;b.policy="turbo=1,pepp=0,eepp=0";CHECK(engine::configure(b,c)&&engineRow(c));
     b.engineSet=true;b.engine=1;CHECK(engine::configure(b,c)&&engineRow(c));
     // bsp-mode= and bsp-policy overrides still apply without bsp-engine=1.
     b=engine::Boot{};b.mode="balanced";b.modeLength=8;CHECK(engine::configure(b,c)&&c.engine&&c.mode==Mode::Balanced);
     b.mode="auto";b.modeLength=4;CHECK(engine::configure(b,c)&&c.mode==Mode::Performance);
     b.mode="perf";CHECK(!engine::configure(b,c));
     b=engine::Boot{};b.policy="capc=80,capr=70";CHECK(engine::configure(b,c)&&c.engine&&c.options.capTrip==80&&c.options.capRelease==70);
     b.policy="pepp=128,turbo=0";CHECK(engine::configure(b,c)&&c.options.p.epp==128&&c.options.e.epp==0&&!c.options.turbo);
     b.policy="sample=100";CHECK(!engine::configure(b,c));b.telemetry=true;CHECK(engine::configure(b,c));
     b=engine::Boot{};b.policy="hold=40";CHECK(!engine::configure(b,c));
     b.boostSet=true;b.boost=1;CHECK(!engine::configure(b,c));b.linkSet=true;b.link=1;CHECK(engine::configure(b,c)&&c.boost&&c.options.holdMS==40);
     b=engine::Boot{};b.truncated=true;CHECK(!engine::configure(b,c));
     for(uint32_t v:{2u,7u}){b=engine::Boot{};b.engineSet=true;b.engine=v;CHECK(!engine::configure(b,c));
         b=engine::Boot{};b.linkSet=true;b.link=v;CHECK(!engine::configure(b,c));b=engine::Boot{};b.boostSet=true;b.boost=v;CHECK(!engine::configure(b,c));}
     // bsp-engine=0: the static path. No -bsp-hwp: observe only; HWP keys, bsp-mode, cap and boost are refused.
     b=engine::Boot{};b.engineSet=true;b.engine=0;CHECK(engine::configure(b,c)&&!c.engine&&!c.hwp&&!c.options.clearInterrupt);
     b.policy="turbo=1,pepp=0,eepp=0";CHECK(!engine::configure(b,c));
     b.hwp=true;CHECK(engine::configure(b,c)&&!c.engine&&c.hwp);
     {Machine m;CHECK(m.start(c.options));for(unsigned i=0;i<8;++i){CHECK(m.cpus[i].readback==(i<4?0x3701u:0x2301u));CHECK(m.io[i].interrupt==5);}}
     b.policy=nullptr;CHECK(engine::configure(b,c)&&!c.options.turbo);
     b.mode="performance";b.modeLength=11;CHECK(!engine::configure(b,c));b.mode=nullptr;
     b.policy="capc=80,capr=70";CHECK(!engine::configure(b,c));b.policy=nullptr;
     b.linkSet=b.boostSet=true;b.link=b.boost=1;CHECK(!engine::configure(b,c));b.boostSet=false;CHECK(engine::configure(b,c)&&c.link&&!c.engine);}
    // compose for every mode x cluster x cap (boost is F4: no input yet).
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));const auto t=engine::table(o);
     const uint64_t expect[3][2][2]={{{0x3701,0x1901},{0x2301,0x1501}},
                                     {{0x80003701,0x80001901},{0x80002301,0x80001501}},
                                     {{0xc0001901,0xc0001901},{0xc0001501,0xc0001501}}};
     for(unsigned mode=0;mode<3;++mode)for(unsigned k=0;k<2;++k)for(unsigned cap=0;cap<2;++cap) {
         const auto &c=m.cpus[k?4:0];
         CHECK(engine::compose(t.rows[mode][k],cap,c,k?CapsE:CapsP)==expect[mode][k][cap]);
     }
     // Unusable capabilities, clamps, and StandbyRow (Lowest..Guaranteed, EPP 192).
     CHECK(!engine::compose(t.rows[0][0],false,m.cpus[0],0));
     CHECK(!engine::compose(t.rows[2][0],false,m.cpus[0],0x01000037));
     CHECK(!engine::compose(engine::StandbyRow,false,m.cpus[0],0x01000037));
     // StandbyRow ignores shifting IA32_HWP_CAPABILITIES[23:16] (0x05, 0x07 P-core; 0x04, 0x0a E-core).
     CHECK(engine::compose(engine::StandbyRow,false,m.cpus[0],CapsP)==0xc0001901u);
     CHECK(engine::compose(engine::StandbyRow,false,m.cpus[0],0x010d1937u)==0xc0001901u);
     CHECK(engine::compose(engine::StandbyRow,false,m.cpus[4],CapsE)==0xc0001501u);
     CHECK(engine::compose(engine::StandbyRow,false,m.cpus[4],0x01091523u)==0xc0001501u);
     engine::Row r{90,engine::Max::Explicit,99,7};CHECK(engine::compose(r,false,m.cpus[0],CapsP)==0x07003737);
     auto noEPP=m.cpus[0];noEPP.features&=~(1U<<10);noEPP.ownedMask=0xffffff;noEPP.original=0x5a123456;
     CHECK(engine::compose(t.rows[1][0],false,noEPP,CapsP)==0x5a003701);}
    // The performance row equals the validated startup request for every override set.
    for(const char *s:{"turbo=1,pepp=0,eepp=0","turbo=0","pmin=20,pmax=40,pepp=64,emin=10,emax=30,eepp=32","turbo=1,pmin=55,emin=35","package=1"}) {
        Machine m;for(auto &c:m.cpus)c.features|=1U<<11;
        const auto o=engine::startupOptions(parse(s));CHECK(m.start(o));const auto t=engine::table(o);
        for(unsigned i=0;i<8;++i)CHECK(engine::compose(t.rows[0][engine::cluster(m.cpus[i])],false,m.cpus[i],m.io[i].caps)==m.cpus[i].proposed);
    }
    // Commits: mode changes, budget, unchanged request, capability change between commits.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Performance);
     CHECK(e.state==engine::State::Dynamic&&!engine::due(e,0));
     e.target=Mode::Balanced;CHECK(engine::due(e,0));
     unsigned reads[8],writes[8];for(unsigned i=0;i<8;++i){reads[i]=m.io[i].reads;writes[i]=m.io[i].writes;}
     CHECK(m.commitAll(e,1000));CHECK(e.mode==Mode::Balanced&&e.commits==1);
     for(unsigned i=0;i<8;++i){CHECK(m.io[i].request==(i<4?0x80003701u:0x80002301u));CHECK(m.io[i].reads-reads[i]==3&&m.io[i].writes-writes[i]==1);
         CHECK(e.cpu[i].postWriteReads==1&&e.cpu[i].seenAfterValid&&!e.cpu[i].seenAfterReadFailed);
         CHECK(e.cpu[i].seen==(i<4?0x3701u:0x2301u)&&e.cpu[i].seenAfter==m.io[i].request&&e.cpu[i].eppMismatches==0);}
     CHECK(!engine::due(e,2000));
     e.target=Mode::Performance;CHECK(!engine::due(e,1000+engine::CommitIntervalNS-1));CHECK(engine::due(e,1000+engine::CommitIntervalNS));
     m.io[2].caps=(CapsP&~UINT64_C(0xff))|0x30;m.io[6].caps=(CapsE&~UINT64_C(0xff00))|0x1000; // highest / guaranteed changed
     e.cap.capped=true;CHECK(m.commitAll(e,3*engine::CommitIntervalNS));CHECK(e.capApplied);
     CHECK(m.io[2].request==0x1901&&m.io[0].request==0x1901&&m.io[6].request==0x1001&&m.io[5].request==0x1501);
     e.cap.capped=false;CHECK(m.commitAll(e,5*engine::CommitIntervalNS));
     CHECK(m.io[2].request==0x3001&&m.io[0].request==0x3701&&m.io[6].request==0x2301);
     for(unsigned i=0;i<8;++i){writes[i]=m.io[i].writes;}
     e.target=Mode::Performance;e.mode=Mode::Balanced;CHECK(m.commitAll(e,7*engine::CommitIntervalNS)); // nothing differs
     for(unsigned i=0;i<8;++i)CHECK(m.io[i].writes==writes[i]);}
    // Post-write observations are diagnostic: firmware can override a successful write. Preserve
    // the raw value, count only supported EPP differences, and leave ownership to the next commit.
    for(unsigned scenario=0;scenario<3;++scenario) {
        Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
        auto &c=m.cpus[0];auto &p=e.cpu[0];auto &io=m.io[0];
        if(scenario==2)c.features&=~(1U<<10);
        auto row=e.rows.rows[1][0];row.max=engine::Max::Explicit;row.maxValue=0x30;
        io.requestWriteXor=scenario==1?UINT64_C(0x100000000):UINT64_C(0x80000000);
        const uint64_t before=p.written;const unsigned r=io.reads,w=io.writes;
        engine::commit(p,c,io,row,false);
        CHECK(io.reads-r==3&&io.writes-w==1&&p.postWriteReads==1);
        CHECK(p.seen==before&&p.written==engine::compose(row,false,c,io.caps));
        CHECK(p.seenAfterValid&&!p.seenAfterReadFailed&&p.seenAfter==(p.written^io.requestWriteXor));
        CHECK(p.eppMismatches==(scenario==0?1u:0u)&&!p.foreign&&!p.fault);
        engine::commit(p,c,io,row,false);
        CHECK(p.foreign&&p.seen==p.seenAfter&&io.reads-r==4&&io.writes-w==1&&p.postWriteReads==1);
    }
    // A failed post-read clears validity, not engine policy. A later successful write recovers it.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     auto &p=e.cpu[0];auto &io=m.io[0];io.failReadAt=io.reads+3;
     CHECK(m.commitAll(e,0));CHECK(e.state==engine::State::Dynamic&&!p.fault&&!p.foreign);
     CHECK(p.postWriteReads==1&&!p.seenAfterValid&&p.seenAfterReadFailed&&p.seenAfter==0&&p.eppMismatches==0);
     const unsigned r=io.reads,w=io.writes;engine::commit(p,m.cpus[0],io,engine::row(e,m.cpus[0]),false);
     CHECK(io.reads-r==2&&io.writes==w&&p.postWriteReads==1&&p.seenAfterReadFailed);
     e.target=Mode::Performance;CHECK(m.commitAll(e,engine::CommitIntervalNS));
     CHECK(p.postWriteReads==2&&p.seenAfterValid&&!p.seenAfterReadFailed&&p.seenAfter==p.written);}
    // Static fallback successful writes also observe exactly once; read failure stays diagnostic.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Performance);
     auto &p=e.cpu[0];auto &io=m.io[0];const unsigned r=io.reads,w=io.writes;
     engine::commitStatic(p,m.cpus[0],io);CHECK(io.reads-r==1&&io.writes-w==1&&p.postWriteReads==1&&p.seenAfterValid);
     io.failReadAt=io.reads+1;engine::commitStatic(p,m.cpus[0],io);
     CHECK(io.reads-r==2&&io.writes-w==2&&p.postWriteReads==2&&!p.seenAfterValid&&p.seenAfterReadFailed&&!p.fault);}
    // A failed write gets no post-read.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     auto &p=e.cpu[0];auto &io=m.io[0];const unsigned r=io.reads;io.failWriteAt=io.writes+1;
     engine::commit(p,m.cpus[0],io,engine::row(e,m.cpus[0]),false);
     CHECK(p.fault&&io.reads-r==2&&p.postWriteReads==0&&!p.seenAfterValid&&!p.seenAfterReadFailed);}
    // Write fault on CPU k of 8 -> the static request on all 8; then the engine never commits.
    for(unsigned k=0;k<8;++k) {
        Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Saver);
        CHECK(engine::due(e,0));m.io[k].failWriteAt=m.io[k].writes+1;
        CHECK(!m.commitAll(e,0));CHECK(e.state==engine::State::Static&&e.faultCPU==int(k)&&e.foreignCPU<0&&e.statics==1);
        for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==m.cpus[i].proposed);
        e.target=Mode::Balanced;CHECK(!engine::due(e,10*engine::CommitIntervalNS));
    }
    // A read fault in the commit is a fault too.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     m.io[3].failReadAt=m.io[3].reads+2;CHECK(!m.commitAll(e,0));CHECK(e.faultCPU==3);for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==m.cpus[i].proposed);}
    // A foreign value found at a commit -> static; the foreign CPU is not written by the commit.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     m.io[5].request=0x80002301;const unsigned w=m.io[5].writes;
     m.commit(e);CHECK(m.io[5].writes==w&&e.cpu[5].foreign);
     CHECK(!engine::finish(e,m.cpus,0));CHECK(e.foreignCPU==5&&e.foreignValue==0x80002301&&e.state==engine::State::Static);}
    // Cap hysteresis from a temperature sequence (3 ticks at or above trip, PROCHOT at once, 10 at or below release).
    {engine::Cap c;uint64_t t=0;
     auto step=[&](int celsius,bool prochot=false,bool valid=true){return engine::capStep(c,valid,celsius,prochot,++t);};
     CHECK(!step(94));CHECK(!step(95));CHECK(!step(96));CHECK(!step(80));CHECK(!step(95));CHECK(!step(95));CHECK(!step(0,false,false));
     CHECK(step(95));CHECK(c.capped&&c.trips==1&&c.lastTripC==95&&c.lastTripNS==t);
     for(unsigned i=0;i<20;++i)CHECK(!step(86));
     for(unsigned i=0;i<9;++i)CHECK(!step(85));CHECK(!step(85,true));
     for(unsigned i=0;i<9;++i)CHECK(!step(60));CHECK(!step(0,false,false));CHECK(step(60));CHECK(!c.capped&&c.lastReleaseNS==t);
     CHECK(step(50,true));CHECK(c.capped&&c.trips==2&&c.lastTripProchot);
     c.trip=0;CHECK(step(99));CHECK(!c.capped);CHECK(!step(120,true));
     c.trip=40;c.release=30;CHECK(!step(45));CHECK(!step(45));CHECK(step(45));c.trip=95;c.release=85;
     for(unsigned i=0;i<9;++i)CHECK(!step(45));CHECK(step(45));CHECK(c.trips==3);}
    // Sensor loss: the package status read faulting caps on the third consecutive tick (PROCHOT is
    // in the same register); two faults and a reading do not; release needs 10 valid ticks.
    {engine::Cap c;uint64_t t=0;
     auto step=[&](int celsius,bool prochot=false,bool valid=true){return engine::capStep(c,valid,celsius,prochot,++t);};
     CHECK(!step(0,false,false));CHECK(!step(0,false,false));CHECK(!step(50));
     CHECK(!step(0,false,false));CHECK(!step(0,false,false));CHECK(step(0,false,false));
     CHECK(c.capped&&c.losses==1&&c.trips==0&&c.lastTripNS==t);
     for(unsigned i=0;i<20;++i)CHECK(!step(0,false,false));CHECK(c.losses==1);   // stays capped, counted once
     for(unsigned i=0;i<9;++i)CHECK(!step(50));CHECK(!step(0,false,false));CHECK(step(50));CHECK(!c.capped);
     // Loss with the cap switched off does nothing.
     c.trip=0;for(unsigned i=0;i<5;++i)CHECK(!step(0,false,false));CHECK(!c.capped);}
    // The engine tick's sequence: the cap commit waits for the 1 s bound but is not lost.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     CHECK(m.commitAll(e,0));e.cap.capped=true;CHECK(!engine::due(e,engine::CommitIntervalNS/2));CHECK(engine::due(e,engine::CommitIntervalNS));
     CHECK(m.commitAll(e,engine::CommitIntervalNS));CHECK(m.io[0].request==0x80001901);}
    // F4 frame boost, Boost.hpp. Clock double: plain nanoseconds.
    {using boost::Window;constexpr uint64_t ms=1000000ULL;
     Window w;uint64_t t=10*ms;
     CHECK(!boost::mark(w,t));                                  // one mark never opens (the first ever)
     CHECK(!boost::mark(w,t+=35*ms));                           // 35 ms after the last: still closed
     CHECK(boost::mark(w,t+=34*ms)&&w.open==1&&w.opens==1);     // second within 34 ms opens
     CHECK(!boost::mark(w,t+=16*ms)&&w.opens==1);               // marks keep it open, no second open
     auto x=boost::expire(w,t+49*ms);CHECK(!x.closed&&x.rearmAt==t+50*ms);
     CHECK(!boost::mark(w,t+=40*ms));x=boost::expire(w,t+10*ms);CHECK(!x.closed&&x.rearmAt==t+50*ms);
     CHECK(boost::active(w,t+50*ms));x=boost::expire(w,t+50*ms);CHECK(x.closed&&w.open==0&&w.closes==1);
     x=boost::expire(w,t+60*ms);CHECK(!x.closed&&!x.rearmAt&&w.closes==1);   // already closed: nothing
     // A key press long after: one mark, no open.
     CHECK(!boost::mark(w,t+=500*ms)&&!w.open);
     // Marks from two CPUs whose timestamps cross still count as close together.
     const uint64_t u=t-1000;CHECK(boost::mark(w,u)&&w.opens==2);
     // The close timer never fires: active() turns false after 2 x hold, the 1 s tick closes it.
     CHECK(boost::active(w,u+100*ms)&&!boost::active(w,u+100*ms+1));
     x=boost::expire(w,u+1000*ms);CHECK(x.closed&&w.closes==2);
     CHECK(boost::validHoldMs(10)&&boost::validHoldMs(1000)&&!boost::validHoldMs(9)&&!boost::validHoldMs(1001));}
    // Targets and IPI counts: all 8 without BigSurfSched, its P mask (4) in enforce.
    {unsigned sent=0;const uint64_t present=0xff;
     CHECK(boost::sendAll(boost::targets(0,present),[&](unsigned){++sent;})==8&&sent==8);
     sent=0;CHECK(boost::sendAll(boost::targets(0x0f,present),[&](unsigned){++sent;})==4&&sent==4);
     CHECK(boost::targets(0x0f,0x03)==0x03&&boost::targets(0xf0,0x0f)==0x0f);}
    // Handler: balanced idle row, boosted to performance, one post-read per successful write.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     CHECK(m.commitAll(e,0));boost::Window w;
     const uint64_t P=0x80003701,E=0x80002301;
     auto in=[&](bool open,uint64_t targets){return boost::Inputs{e.state,e.target,e.cap.capped,open,targets};};
     auto handleAll=[&](const boost::Inputs &i){for(unsigned c=0;c<8;++c)boost::handle(e.cpu[c],m.cpus[c],m.io[c],e,i,c,w);};
     unsigned reads[8],writes[8];for(unsigned i=0;i<8;++i){reads[i]=m.io[i].reads;writes[i]=m.io[i].writes;}
     handleAll(in(true,0xff));
     for(unsigned i=0;i<8;++i){CHECK(m.io[i].request==(i<4?P&0xffffff:E&0xffffff));CHECK(m.io[i].reads-reads[i]==1&&m.io[i].writes-writes[i]==1);
         CHECK(e.cpu[i].postWriteReads==2&&e.cpu[i].seenAfterValid&&e.cpu[i].seenAfter==m.io[i].request&&e.cpu[i].seen==(i<4?0x3701u:0x2301u));}
     handleAll(in(true,0xff));for(unsigned i=0;i<8;++i)CHECK(m.io[i].writes-writes[i]==1&&m.io[i].reads-reads[i]==1);   // unchanged: no write/read
     handleAll(in(false,0xff));for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?P:E)&&m.io[i].reads-reads[i]==2&&e.cpu[i].postWriteReads==3);
     // P targets only.
     handleAll(in(true,0x0f));for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?P&0xffffff:E));
     // A commit while open sees the handler's writes as its own and keeps the boost (no static).
     for(unsigned i=0;i<8;++i)engine::commit(e.cpu[i],m.cpus[i],m.io[i],boost::row(e,in(true,0x0f),i,m.cpus[i]),e.cap.capped);
     CHECK(engine::finish(e,m.cpus,engine::CommitIntervalNS));for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?P&0xffffff:E));
     // Open/close races: IPIs of an open and a close delivered in either order, or the open's IPI
     // after the close: every CPU ends with the request of the final state.
     handleAll(in(false,0xff));handleAll(in(false,0xff));for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?P:E));
     handleAll(in(true,0xff));handleAll(in(true,0xff));for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?P&0xffffff:E&0xffffff));
     // Cap engaged while open: no boost, max at guaranteed.
     e.cap.capped=true;handleAll(in(true,0xff));CHECK(m.io[0].request==0x80001901&&m.io[4].request==0x80001501);
     e.cap.capped=false;
     // Performance mode: the boost changes nothing; saver never boosts.
     for(unsigned i=0;i<8;++i){
         CHECK(&boost::row(e,{e.state,Mode::Performance,false,true,0xff},i,m.cpus[i])==&boost::row(e,{e.state,Mode::Performance,false,false,0xff},i,m.cpus[i]));
         CHECK(&boost::row(e,{e.state,Mode::Saver,false,true,0xff},i,m.cpus[i])==&e.rows.rows[2][engine::cluster(m.cpus[i])]);}
     // A write fault in the handler: recorded, the tick goes static and the static path runs.
     m.io[5].failWriteAt=m.io[5].writes+1;handleAll(in(false,0xff));CHECK(w.faultCPU==5);
     CHECK(boost::takeFault(e,w)&&e.state==engine::State::Static&&e.faultCPU==5&&e.statics==1);
     for(unsigned i=0;i<8;++i)engine::commitStatic(e.cpu[i],m.cpus[i],m.io[i]);
     CHECK(m.io[0].request==m.cpus[0].proposed&&m.io[4].request==m.cpus[4].proposed);
     // Static: handlers write nothing; a second takeFault does nothing.
     const unsigned before=m.io[0].writes;handleAll(in(true,0xff));CHECK(m.io[0].writes==before&&!boost::takeFault(e,w));}
    // Boost post-read observes firmware overrides without retries, writes or policy faults.
    for(unsigned scenario=0;scenario<3;++scenario) {
        Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
        CHECK(m.commitAll(e,0));auto &p=e.cpu[0];auto &io=m.io[0];auto &c=m.cpus[0];boost::Window w;
        if(scenario==2)c.features&=~(1U<<10);
        io.requestWriteXor=scenario==1?UINT64_C(0x100000000):UINT64_C(0x80000000);
        const unsigned r=io.reads,wr=io.writes;const uint64_t seen=p.seen;
        const boost::Inputs in{e.state,e.target,false,true,0xff};
        boost::handle(p,c,io,e,in,0,w);
        CHECK(io.reads-r==1&&io.writes-wr==1&&p.postWriteReads==2);
        CHECK(p.seen==seen&&p.seenAfterValid&&!p.seenAfterReadFailed&&p.seenAfter==(p.written^io.requestWriteXor));
        CHECK(p.eppMismatches==(scenario==0?1u:0u)&&w.faultCPU==-1&&!p.fault&&!p.foreign);
        boost::handle(p,c,io,e,in,0,w);
        CHECK(io.reads-r==1&&io.writes-wr==1&&p.postWriteReads==2); // no rewrite or read retry
        CHECK(!boost::takeFault(e,w)&&e.state==engine::State::Dynamic);
    }
    // Boost post-read failure invalidates the previous observation; next successful write recovers.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     CHECK(m.commitAll(e,0));auto &p=e.cpu[0];auto &io=m.io[0];boost::Window w;
     const uint64_t seen=p.seen;const unsigned r=io.reads,wr=io.writes;io.failReadAt=io.reads+1;
     boost::handle(p,m.cpus[0],io,e,{e.state,e.target,false,true,0xff},0,w);
     CHECK(io.reads-r==1&&io.writes-wr==1&&p.postWriteReads==2);
     CHECK(p.seen==seen&&!p.seenAfterValid&&p.seenAfterReadFailed&&p.seenAfter==0&&p.eppMismatches==0);
     CHECK(w.faultCPU==-1&&!boost::takeFault(e,w)&&e.state==engine::State::Dynamic);
     boost::handle(p,m.cpus[0],io,e,{e.state,e.target,false,true,0xff},0,w);
     CHECK(io.reads-r==1&&io.writes-wr==1&&p.postWriteReads==2&&p.seenAfterReadFailed);
     boost::handle(p,m.cpus[0],io,e,{e.state,e.target,false,false,0xff},0,w);
     CHECK(io.reads-r==2&&io.writes-wr==2&&p.postWriteReads==3&&p.seenAfterValid&&!p.seenAfterReadFailed&&p.seenAfter==p.written);
     io.failWriteAt=io.writes+1;boost::handle(p,m.cpus[0],io,e,{e.state,e.target,false,true,0xff},0,w);
     CHECK(io.reads-r==2&&io.writes-wr==3&&p.postWriteReads==3&&w.faultCPU==0);}
    // bsp-policy=hold= (F4): 10..1000 ms, default 50; flagged so the kext refuses it without bsp-boost=1.
    {Options o;CHECK(parseOptions("hold=80",o)&&o.holdMS==80&&o.holdSpecified&&!o.capSpecified&&!o.hwpSpecified);
     CHECK(parseOptions("hold=10",o)&&parseOptions("hold=1000",o));CHECK(!parseOptions("hold=9",o)&&!parseOptions("hold=1001",o));
     CHECK(!parseOptions("hold=50,hold=60",o));CHECK(parseOptions("capc=90,capr=80,hold=200",o)&&o.holdMS==200&&o.capTrip==90);
     CHECK(parseOptions("turbo=1",o)&&o.holdMS==50&&!o.holdSpecified);}
    // The kext's sequence (BigSurfPower.cpp boostMark/boostExpire/boostIPI/boostTick) against doubles:
    // IPIs only where they change a request, close by the tick when the timer never fires.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     CHECK(m.commitAll(e,0));boost::Window w;constexpr uint64_t ms=1000000ULL;
     uint8_t interactive=0;unsigned ipis=0;
     auto deliver=[&](uint64_t now,uint64_t mask){
         const auto in=boost::inputs(e,w,interactive,0xff,now);
         if(!boost::affects(in))return;
         ipis+=boost::sendAll(mask,[&](unsigned c){
             const unsigned r=m.io[c].reads,wr=m.io[c].writes;
             boost::handle(e.cpu[c],m.cpus[c],m.io[c],e,boost::inputs(e,w,interactive,0xff,now),c,w);
             const unsigned writes=m.io[c].writes-wr;
             CHECK(writes<=1&&m.io[c].reads-r==(writes && m.io[c].writes!=m.io[c].failWriteAt?1u:0u));});};
     auto markAt=[&](uint64_t now){if(boost::mark(w,now)){const auto in=boost::inputs(e,w,interactive,0xff,now);w.openTargets=in.targets;deliver(now,in.targets);}};
     auto tick=[&](uint64_t now){if(boost::takeFault(e,w))return true;if(boost::expire(w,now).closed)deliver(now,w.openTargets);return false;};
     markAt(1000*ms);markAt(1016*ms);CHECK(ipis==8&&m.io[0].request==0x3701&&m.io[7].request==0x2301);
     for(uint64_t t=1032;t<1500;t+=16)markAt(t*ms);CHECK(ipis==8&&w.opens==1);
     // No close timer: the tick at 2 s closes, 8 IPIs, every CPU back on the balanced row.
     CHECK(!tick(2000*ms));CHECK(ipis==16&&!w.open&&m.io[0].request==0x80003701&&m.io[7].request==0x80002301);
     // BigSurfSched in enforce: the P mask, 4 IPIs each way.
     interactive=0x0f;markAt(3000*ms);markAt(3010*ms);CHECK(ipis==20&&m.io[0].request==0x3701&&m.io[4].request==0x80002301);
     interactive=0;CHECK(!tick(4000*ms));CHECK(ipis==24&&m.io[0].request==0x80003701);   // close goes to the opening targets
     // Performance mode: marks open the window but send no IPI and write nothing.
     e.target=Mode::Performance;CHECK(m.commitAll(e,5*engine::CommitIntervalNS));const unsigned before=ipis;
     markAt(6000*ms);markAt(6010*ms);CHECK(w.open&&ipis==before);CHECK(!tick(7000*ms));CHECK(ipis==before);
     // A handler fault: the next tick takes the static path.
     e.target=Mode::Balanced;CHECK(m.commitAll(e,8*engine::CommitIntervalNS));
     m.io[2].failWriteAt=m.io[2].writes+1;markAt(9000*ms);markAt(9010*ms);CHECK(w.faultCPU==2);
     CHECK(tick(9100*ms)&&e.state==engine::State::Static);
     for(unsigned i=0;i<8;++i)engine::commitStatic(e.cpu[i],m.cpus[i],m.io[i]);
     CHECK(m.io[2].request==m.cpus[2].proposed);
     const unsigned after=ipis;markAt(10000*ms);markAt(10010*ms);CHECK(ipis==after);}
    // The peer side (BigSurfAccel performTransaction): one mark call per frame, none with a null link
    // or a null mark; the kext's mark function is the Window's mark.
    {static boost::Window w;static unsigned calls;calls=0;
     struct F{static void mark(uint32_t,uint64_t now){++calls;boost::mark(w,now);}};
     Link l {LinkVersion,sizeof(Link),nullptr,0,0,{},{},0};
     CHECK(sizeof(Link)==40&&!linkStandby(nullptr)&&!linkStandby(&l));
     __atomic_store_n(&l.standby,1u,__ATOMIC_RELEASE);CHECK(linkStandby(&l));
     __atomic_store_n(&l.standby,0u,__ATOMIC_RELEASE);CHECK(!linkStandby(&l));
     CHECK(!linkMark(nullptr,boost::Frame,1)&&!linkMark(&l,boost::Frame,1)&&calls==0);
     l.mark=&F::mark;CHECK(linkMark(&l,boost::Frame,1000000)&&calls==1&&!w.open);
     CHECK(linkMark(&l,boost::Frame,17000000)&&calls==2&&w.open&&w.opens==1);}
    // off-core forward: BigSurfPower's pmThreadGoingOffCore entry calls the one registered client.
    {using namespace offcore;
     static Block b;b={Version,sizeof(Block),0,nullptr};
     static unsigned calls,inside;static uint64_t seen[4];static bool unregisterInside;
     struct C{
         static void sched(uint64_t t,int term,uint64_t last,int run){
             ++calls;++inside;seen[0]=t;seen[1]=uint64_t(term);seen[2]=last;seen[3]=uint64_t(run);
             // A call in flight when the control path unregisters: it runs to its end with its arguments.
             if(unregisterInside)CHECK(unregisterClient(&b,&sched));
             --inside;}
         static void other(uint64_t,int,uint64_t,int){++calls;}};
     calls=0;forward(b,1,0,2,1);CHECK(calls==0);                          // no client: nothing called
     CHECK(registerClient(&b,&C::sched)==Reg::NotForwarding&&!b.client);  // table not registered yet
     CHECK(registerClient(nullptr,&C::sched)==Reg::NoBlock);              // BigSurfPower absent
     b.forwarding=1;
     b.size=8;CHECK(registerClient(&b,&C::sched)==Reg::NoBlock);b.size=sizeof(Block);
     b.version=2;CHECK(registerClient(&b,&C::sched)==Reg::NoBlock);b.version=Version;
     CHECK(registerClient(&b,nullptr)==Reg::NoBlock);
     CHECK(registerClient(&b,&C::sched)==Reg::Registered&&b.client==&C::sched);
     CHECK(registerClient(&b,&C::sched)==Reg::Taken&&registerClient(&b,&C::other)==Reg::Taken&&b.client==&C::sched);
     forward(b,0xffffff8012345678ull,1,777,0);
     CHECK(calls==1&&seen[0]==0xffffff8012345678ull&&seen[1]==1&&seen[2]==777&&seen[3]==0);
     CHECK(!unregisterClient(&b,&C::other)&&b.client==&C::sched);       // only the holder clears the slot
     unregisterInside=true;forward(b,5,0,6,1);unregisterInside=false;
     CHECK(calls==2&&seen[0]==5&&seen[2]==6&&inside==0&&!b.client);
     forward(b,7,0,8,1);CHECK(calls==2);                                  // gone from the next switch on
     CHECK(!unregisterClient(&b,&C::sched));
     CHECK(registerClient(&b,&C::other)==Reg::Registered);forward(b,7,0,8,1);CHECK(calls==3);}
    // Runtime standby HWP StandbyRow hold and wake restore (Engine.hpp enterStandby/leaveStandby):
    // immediate StandbyRow commit (0xc0001901 on P-core, 0xc0001501 on E-core) bypassing due()'s 1 s throttle,
    // engineTick suppression while standbyActive, and wake restore to engineRequested across Performance, Balanced,
    // Saver (even when requested == preMode) and mid-standby mode changes without foreign=true.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));
     engine::Engine e;engine::start(e,m.cpus,o,Mode::Performance);
     engine::StandbyHold hold;engine::StandbyLeave out;
     Mode requested=Mode::Performance;
     // Leaving when no standby hold is active writes nothing and does not re-arm the tick.
     const unsigned r0=m.io[0].reads,w0=m.io[0].writes;
     engine::leaveStandby(e,hold,requested,true,100,out,[&](uint64_t now){m.commitAll(e,now);});
     CHECK(!out.wasActive&&!out.applied&&!out.resumeTick&&m.io[0].reads==r0&&m.io[0].writes==w0);

     // Display sleep 50 ms after a commit (inside CommitIntervalNS): bypasses due() and commits StandbyRow
     // (0xc0001901 on P-cores, 0xc0001501 on E-cores) with 2 pre-reads + 1 write + 1 post-read per CPU.
     e.lastCommitNS=1000;e.commits=1;
     unsigned reads[8],writes[8];
     for(unsigned i=0;i<8;++i){reads[i]=m.io[i].reads;writes[i]=m.io[i].writes;}
     engine::enterStandby(e,hold,true,1000+50000000ULL,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(engine::standbyActive(hold)&&hold.applied&&hold.standbyHeld&&!hold.preStandby);
     CHECK(e.state==engine::State::Dynamic&&e.standbyApplied&&std::strcmp(engine::policyName(e),"standby")==0&&e.commits==2);
     CHECK(hold.cpu0Written==0xc0001901u&&hold.cpu4Written==0xc0001501u);
     for(unsigned i=0;i<8;++i) {
         const uint64_t expected=i<4?0xc0001901u:0xc0001501u;
         CHECK(m.io[i].request==expected&&e.cpu[i].written==expected&&!e.cpu[i].foreign&&!e.cpu[i].fault);
         CHECK(m.io[i].reads-reads[i]==3&&m.io[i].writes-writes[i]==1);
     }
     // Double enterStandby is a no-op and preserves preMode=Performance.
     engine::enterStandby(e,hold,true,1000+60000000ULL,[&](uint64_t){CHECK(false);});
     CHECK(hold.preMode==Mode::Performance&&m.io[0].writes-writes[0]==1);

     // Wake 200 ms later (still inside CommitIntervalNS, requested == preMode == Performance): commits back to
     // Performance (0x3701 / 0x2301) before relight, foreignCPU stays -1, and subsequent 1 s ticks commit cleanly.
     engine::leaveStandby(e,hold,requested,true,1000+250000000ULL,out,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(!engine::standbyActive(hold)&&out.wasActive&&out.applied&&out.resumeTick&&e.foreignCPU==-1);
     CHECK(!e.standbyApplied&&std::strcmp(engine::policyName(e),"performance")==0);
     CHECK(out.preMode==Mode::Performance&&out.standbyHeld&&!out.restoredStandby&&out.restoredMode==Mode::Performance);
     CHECK(out.cpu0Written==0xc0001901u&&out.cpu4Written==0xc0001501u);
     for(unsigned i=0;i<8;++i) {
         const uint64_t expected=i<4?0x3701u:0x2301u;
         CHECK(m.io[i].request==expected&&e.cpu[i].written==expected&&!e.cpu[i].foreign&&!e.cpu[i].fault);
     }
     e.target=Mode::Saver;
     CHECK(engine::due(e,3*engine::CommitIntervalNS)&&m.commitAll(e,3*engine::CommitIntervalNS)&&e.state==engine::State::Dynamic);
     e.target=Mode::Performance;
     CHECK(engine::due(e,5*engine::CommitIntervalNS)&&m.commitAll(e,5*engine::CommitIntervalNS)&&e.state==engine::State::Dynamic);

     // engineModeSysctl changes engineRequested to Balanced mid-standby: CPUs stay on StandbyRow until wake,
     // and wake restores Balanced directly without visiting Performance.
     engine::enterStandby(e,hold,true,5*engine::CommitIntervalNS+1000,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     requested=Mode::Balanced;
     CHECK(m.io[0].request==0xc0001901u&&m.io[4].request==0xc0001501u);
     engine::leaveStandby(e,hold,requested,true,70*engine::CommitIntervalNS,out,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(out.applied&&out.resumeTick&&out.preMode==Mode::Performance&&out.standbyHeld&&out.restoredMode==Mode::Balanced);
     for(unsigned i=0;i<8;++i) {
         const uint64_t expected=i<4?0x80003701u:0x80002301u;
         CHECK(m.io[i].request==expected&&e.cpu[i].written==expected&&!e.cpu[i].foreign);
     }
     // Vary the efficiency point without changing the ceiling. Leaving standby must restore Balanced.
     for(unsigned i=0;i<4;++i)m.io[i].caps=0x010d1937u;
     for(unsigned i=4;i<8;++i)m.io[i].caps=0x01091523u;
     engine::enterStandby(e,hold,true,71*engine::CommitIntervalNS,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(m.io[0].request==0xc0001901u&&m.io[4].request==0xc0001501u&&hold.cpu0Written==0xc0001901u&&hold.cpu4Written==0xc0001501u);
     engine::leaveStandby(e,hold,requested,true,72*engine::CommitIntervalNS,out,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(out.applied&&out.resumeTick&&out.preMode==Mode::Balanced&&out.restoredMode==Mode::Balanced&&e.foreignCPU==-1);
     for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?0x80003701u:0x80002301u)&&!e.cpu[i].foreign);
     for(unsigned i=0;i<4;++i)m.io[i].caps=CapsP;
     for(unsigned i=4;i<8;++i)m.io[i].caps=CapsE;

     // Entering standby from Mode::Saver transitions policyName to "standby" (0xc0001901 / 0xc0001501, zero redundant
     // WRMSRs when capabilities match) and leaving with requested == Saver restores "saver" cleanly; leaving when
     // requested changed to Performance mid-standby commits 0x3701 / 0x2301 despite e.mode == Saver.
     e.target=requested=Mode::Saver;
     CHECK(m.commitAll(e,74*engine::CommitIntervalNS)&&e.mode==Mode::Saver);
     for(unsigned i=0;i<8;++i)writes[i]=m.io[i].writes;
     engine::enterStandby(e,hold,true,74*engine::CommitIntervalNS+100,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(engine::standbyActive(hold)&&hold.applied&&hold.preMode==Mode::Saver&&hold.standbyHeld);
     CHECK(std::strcmp(engine::policyName(e),"standby")==0);
     for(unsigned i=0;i<8;++i) {
         CHECK(m.io[i].request==(i<4?0xc0001901u:0xc0001501u)&&m.io[i].writes==writes[i]&&!e.cpu[i].foreign);
     }
     engine::leaveStandby(e,hold,requested,true,80*engine::CommitIntervalNS,out,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(!engine::standbyActive(hold)&&out.applied&&out.resumeTick&&out.restoredMode==Mode::Saver&&!out.restoredStandby&&e.foreignCPU==-1);
     CHECK(std::strcmp(engine::policyName(e),"saver")==0);
     for(unsigned i=0;i<8;++i) {
         CHECK(m.io[i].request==(i<4?0xc0001901u:0xc0001501u)&&m.io[i].writes==writes[i]&&!e.cpu[i].foreign);
     }
     engine::enterStandby(e,hold,true,81*engine::CommitIntervalNS,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     requested=Mode::Performance;
     engine::leaveStandby(e,hold,requested,true,82*engine::CommitIntervalNS,out,[&](uint64_t now){CHECK(m.commitAll(e,now));});
     CHECK(out.applied&&out.resumeTick&&out.preMode==Mode::Saver&&out.restoredMode==Mode::Performance&&e.foreignCPU==-1);
     for(unsigned i=0;i<8;++i) {
         CHECK(m.io[i].request==(i<4?0x3701u:0x2301u)&&m.io[i].writes-writes[i]==1&&!e.cpu[i].foreign);
     }}

    // bsp-boost=1 + standby HWP transition: Balanced mode with an open P-core boost window (EPP 0 on CPUs 0..3)
    // cancels the boost window after standbyActive is set, commits StandbyRow (0xc0001901 / 0xc0001501 on all 8
    // CPUs) without foreign=true, suppresses boost::affects/boosts and boost::handle writes across standby, and
    // restores unboosted Mode::Balanced with boost re-enabled after wake.
    {Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));
     engine::Engine e;engine::start(e,m.cpus,o,Mode::Balanced);
     CHECK(m.commitAll(e,0));
     boost::Window w;constexpr uint64_t ms=1000000ULL;
     engine::StandbyHold hold;engine::StandbyLeave out;
     auto commitBoost=[&](uint64_t now) {
         for(unsigned i=0;i<8;++i) {
             const auto &r=boost::row(e,boost::inputs(e,w,0x0f,0xff,now,engine::standbyActive(hold)),i,m.cpus[i]);
             engine::commit(e.cpu[i],m.cpus[i],m.io[i],r,e.cap.capped);
         }
         return engine::finish(e,m.cpus,now);
     };
     CHECK(!boost::mark(w,100*ms)&&boost::mark(w,116*ms));
     for(unsigned i=0;i<4;++i)boost::handle(e.cpu[i],m.cpus[i],m.io[i],e,boost::inputs(e,w,0x0f,0xff,116*ms),i,w);
     CHECK(m.io[0].request==0x3701u&&m.io[4].request==0x80002301u);

     engine::enterStandby(e,hold,true,120*ms,[&](uint64_t now){CHECK(commitBoost(now));},[&]{return boost::cancel(w);});
     CHECK(hold.applied&&e.standbyApplied&&!w.open);
     CHECK(!boost::affects(boost::inputs(e,w,0x0f,0xff,120*ms,engine::standbyActive(hold))));
     for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?0xc0001901u:0xc0001501u)&&!e.cpu[i].foreign);
     const unsigned wBefore=m.io[0].writes;
     boost::handle(e.cpu[0],m.cpus[0],m.io[0],e,boost::inputs(e,w,0x0f,0xff,121*ms,engine::standbyActive(hold)),0,w);
     CHECK(m.io[0].writes==wBefore&&m.io[0].request==0xc0001901u);

     engine::leaveStandby(e,hold,Mode::Balanced,true,65000*ms,out,[&](uint64_t now){CHECK(commitBoost(now));});
     CHECK(out.applied&&out.resumeTick&&e.mode==Mode::Balanced&&!e.standbyApplied&&e.foreignCPU==-1);
     CHECK(boost::affects(boost::inputs(e,w,0x0f,0xff,65000*ms,engine::standbyActive(hold))));
     for(unsigned i=0;i<8;++i)CHECK(m.io[i].request==(i<4?0x80003701u:0x80002301u)&&!e.cpu[i].foreign);}

    // Engine Off, lifecycle stopped at exit, or hardware write fault during standby commit: static fallback runs
    // and resumeTick stays false.
    {engine::Engine offEngine;engine::StandbyHold hold;engine::StandbyLeave out;
     engine::enterStandby(offEngine,hold,true,100,[&](uint64_t){CHECK(false);});
     CHECK(engine::standbyActive(hold)&&!hold.applied&&hold.preState==engine::State::Off);
     engine::leaveStandby(offEngine,hold,Mode::Performance,true,200,out,[&](uint64_t){CHECK(false);});
     CHECK(!engine::standbyActive(hold)&&!out.applied&&!out.resumeTick&&out.restoredState==engine::State::Off);

     Machine m;const auto o=engine::startupOptions(performanceOptions);CHECK(m.start(o));
     engine::Engine e;engine::start(e,m.cpus,o,Mode::Performance);
     m.io[4].failWriteAt=m.io[4].writes+1;
     engine::enterStandby(e,hold,true,500,[&](uint64_t now){CHECK(!m.commitAll(e,now));});
     CHECK(!hold.applied&&hold.preState==engine::State::Dynamic&&hold.standbyState==engine::State::Static&&e.faultCPU==4);
     engine::leaveStandby(e,hold,Mode::Performance,true,1000,out,[&](uint64_t){CHECK(false);});
     CHECK(!out.applied&&!out.resumeTick&&out.standbyState==engine::State::Static&&out.restoredState==engine::State::Static);

     Machine m2;CHECK(m2.start(o));engine::Engine e2;engine::start(e2,m2.cpus,o,Mode::Performance);
     engine::enterStandby(e2,hold,true,500,[&](uint64_t now){CHECK(m2.commitAll(e2,now));});
     engine::leaveStandby(e2,hold,Mode::Performance,false,1000,out,[&](uint64_t){CHECK(false);});
     CHECK(out.applied&&!out.resumeTick&&e2.standbyApplied&&!e2.standbyTarget&&engine::due(e2,500+engine::CommitIntervalNS));}
    std::printf("EngineTests: PASS checks=%u\n",checks);
}
