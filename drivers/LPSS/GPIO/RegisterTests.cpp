// SPDX-License-Identifier: BSD-3-Clause
#include "LunarRegisters.hpp"
#include "SurfaceWakeRoute.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

struct Mock {
    uint32_t words[16384]{}; unsigned reads=0,writes=0; uint32_t lastOffset=0,lastValue=0;
    uint64_t ignoreWrites=0; unsigned inaccessibleAfterWrite=0; bool forbidAccess=false;
    Mock() {words[0]=0x110u<<16;}
    uint32_t read(uint32_t o) {
        assert(!forbidAccess&&!(o&3)&&o<sizeof(words));
        reads++;
        return inaccessibleAfterWrite&&writes>=inaccessibleAfterWrite?0xffffffffu:words[o/4];
    }
    void write(uint32_t o,uint32_t v) {
        assert(!forbidAccess&&!(o&3)&&o<sizeof(words)); writes++;lastOffset=o;lastValue=v;
        if(writes<64&&(ignoreWrites&(1ull<<writes))) return;
        // Literal mock hardware status bank: write-one-to-clear, never RMW.
        if(o>=0x200&&o<0x210) words[o/4]&=~v; else words[o/4]=v;
    }
};
namespace {
const Lunar::Topology directTopology{0xd0,0x110,0x130,0x200,0x210,16,3,{{25,0x600},{24,0x790},{18,0x910}}};
constexpr uint32_t directBit=1u<<19, directCfg=0x80100100; // actual kit032 firmware image
void powerButtonWake() {
    constexpr uint8_t specifier[] = {14, 0, 0, 0, 7, 0, 0, 0};
    assert(SurfacePowerWake::parentInterrupt("io-apic-0", specifier, sizeof(specifier)));
    assert(!SurfacePowerWake::parentInterrupt("io-apic-1", specifier, sizeof(specifier)));
    assert(!SurfacePowerWake::parentInterrupt("io-apic-0", specifier, sizeof(specifier) - 1));

    Mock io;
    Lunar::Registers<Mock> regs(directTopology, io, 0x110);
    constexpr int pin = SurfacePowerWake::pin;
    constexpr uint32_t bit = 1u << 3, bank = 0x204, enable = 0x214, pad = 0x7c0;
    io.words[0x134/4] = bit;
    assert(regs.configure(pin, 3) && regs.mask(pin, true));
    Lunar::SavedInterrupt saved;
    assert(regs.capture(pin, saved) && regs.mask(pin, false));
    assert(regs.configure(pin, SurfacePowerWake::fallingEdge));
    assert((io.words[pad/4] & ((3u << 25) | (1u << 23))) == ((1u << 25) | (1u << 23)));
    regs.acknowledge(1, bit);
    assert(regs.mask(pin, true) && io.words[enable/4] == bit);

    uint32_t status;
    io.words[bank/4] = 0xffffffffu;
    assert(!regs.wakePending(pin, status) && status == 0xffffffffu);
    io.words[bank/4] = 1u << 15; // SAM only
    assert(!regs.wakePending(pin, status) && status == (1u << 15));
    io.words[bank/4] |= bit;
    assert(regs.wakePending(pin, status) && status == (bit | (1u << 15)));
    regs.quiesce(1);
    assert(io.words[bank/4] == 0 && status == (bit | (1u << 15)));
    assert(regs.restore(pin, saved) && regs.mask(pin, true));
    assert(io.words[pad/4] == saved.pad[0] && io.words[enable/4] == bit);
    puts("PASS power-button GPIO wake: parent GSI, falling edge, pin-specific pre-clear status, awake edge restoration");
}
void firmware(Mock &io) {
    // Local pin44 is group1/bit19; unrelated group bits must survive every path.
    io.words[0x8c0/4]=directCfg|2;io.words[0x8c4/4]=0x2400|108;io.words[0x8c8/4]=0x51;
    io.words[0x134/4]=2;io.words[0x214/4]=directBit|2;
}
void original(const Mock &io,bool quiesced=false) {
    assert((io.words[0x8c0/4]&~2u)==directCfg&&io.words[0x8c4/4]==(0x2400|108)&&io.words[0x8c8/4]==0x51);
    // A resume masks every pad first (intel_gpio_irq_init); only the handed-back
    // original enable returns. Unrelated ownership bits always survive.
    assert(io.words[0x134/4]==2&&io.words[0x214/4]==(quiesced?directBit:(directBit|2)));
}
// Lifecycle scheduling model, using the production register transactions. The
// model is not an IOKit/PM ordering test. Forbidden-access assertions cover the
// paths that must retain an original without touching suspended MMIO.
struct DirectLifecycle {
    Mock io; Lunar::Registers<Mock> regs; Lunar::DirectInterrupt state;
    Lunar::SavedInterrupt pm; bool awake=true, registered=false, stopped=false, unresolved=false, retaken=false;
    DirectLifecycle():regs(directTopology,io,0x110) {firmware(io);}
    void claim() {
        unsigned type=0;Lunar::SavedInterrupt observed;
        assert(regs.takeDirect(44,108,true,state,type,observed)==Lunar::DirectResult::success&&type==8);
        registered=true;
    }
    void sleep() {assert(regs.capture(44,pm));assert(regs.mask(44,false));awake=false;io.forbidAccess=true;}
    void unregisterPin() {registered=false;state.released=true;if(awake)assert(regs.restoreDirect(44,state));}
    // BigSurfGPIO::setPowerState(on) order: quiesce, released original, re-take, restore.
    bool resume() {
        io.forbidAccess=false;awake=true;
        for(unsigned g=0;g<3;g++)regs.quiesce(g);
        if(state.pending&&state.released){assert(regs.restoreDirect(44,state));return true;}
        if(!registered)return true;
        if(!regs.resumeDirect(44,state,retaken))return false;
        return regs.restore(44,pm);
    }
    void stop() {
        stopped=true;registered=false;state.released=true;
        if(awake)assert(regs.restoreDirect(44,state));else unresolved=state.pending;
    }
};
void directTests() {
    using SurfaceTouchRoute::matches;
    assert(matches("TPL1","MSHW0584","\\_SB.GPI1",44,108));
    for(auto node:{"TPL0","TPL2","MSHW0584",""})assert(!matches(node,"MSHW0584","\\_SB.GPI1",44,108));
    assert(!matches("TPL1","MSHW0585","\\_SB.GPI1",44,108));
    assert(!matches("TPL1","MSHW0584","\\_SB.GPI5",44,108));
    assert(!matches("TPL1","MSHW0584","\\_SB.GPI1",45,108));
    assert(!matches("TPL1","MSHW0584","\\_SB.GPI1",44,109));
    assert(!matches(nullptr,"MSHW0584","\\_SB.GPI1",44,108));
    assert(SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-0",108,3));
    for(uint32_t flags:{0u,1u,2u,7u})assert(!SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-0",108,flags));
    assert(!SurfaceTouchRoute::apic("TPL1","MSHW0584","io-apic-1",108,3));
    // IOACPI flags3 are not polarity. Require real _CRS level/active-low and
    // fold that downstream inversion into the known firmware RXINV0 input.
    uint8_t resource[]={0x89,6,0,0x0d,1,108,0,0,0,0x79,0};uint32_t flags=0;
    assert(SurfaceTouchRoute::interruptResource(resource,sizeof(resource),flags)&&flags==0x0d);
    for(size_t n=0;n<sizeof(resource);n++)assert(!SurfaceTouchRoute::interruptResource(resource,n,flags));
    for(uint8_t bad:{uint8_t(1),uint8_t(3),uint8_t(7),uint8_t(4),uint8_t(0x25)}) {
        resource[3]=bad;assert(!SurfaceTouchRoute::interruptResource(resource,sizeof(resource),flags));
    }
    resource[3]=0x0d;resource[5]=109;assert(!SurfaceTouchRoute::interruptResource(resource,sizeof(resource),flags));resource[5]=108;
    resource[4]=2;assert(!SurfaceTouchRoute::interruptResource(resource,sizeof(resource),flags));resource[4]=1;
    uint8_t duplicate[20];for(unsigned i=0;i<9;i++)duplicate[i]=duplicate[9+i]=resource[i];duplicate[18]=0x79;duplicate[19]=0;
    assert(!SurfaceTouchRoute::interruptResource(duplicate,sizeof(duplicate),flags));
    unsigned type=0;
    assert(SurfaceTouchRoute::decode(0x80100102,108,true,type)&&type==8);
    assert(!SurfaceTouchRoute::decode(directCfg|(1u<<23),108,true,type));
    assert(!SurfaceTouchRoute::decode(directCfg|(1u<<25),108,false,type));
    assert(!SurfaceTouchRoute::decode(directCfg,108,false,type));
    for(uint32_t bad:{directCfg&~(1u<<20),directCfg|(1u<<10),directCfg|(1u<<19),directCfg|(1u<<18),
        directCfg|(1u<<17),directCfg|(1u<<9),directCfg&~(1u<<8),directCfg|(1u<<25),directCfg|(2u<<25),directCfg|(3u<<25)}) {
        Mock io;firmware(io);io.words[0x8c0/4]=bad;Lunar::Registers<Mock> regs(directTopology,io,0x110);
        Lunar::DirectInterrupt state;Lunar::SavedInterrupt observed;unsigned irq=0;
        assert(regs.takeDirect(44,108,true,state,irq,observed)==Lunar::DirectResult::invalid&&io.writes==0&&!state.pending);
    }
    for(unsigned failure=0;failure<8;failure++) {
        Mock io;firmware(io);Lunar::Registers<Mock> regs(directTopology,io,0x110);
        if(failure==0)io.words[0x180/4]=1; // PAD_OWN lost.
        if(failure==1)io.words[0x118/4]=directBit;
        if(failure==2)io.words[0]=0xffffffffu;
        if(failure==3)io.words[0x134/4]=0xffffffffu;
        if(failure==4)io.words[0x8c0/4]=0xffffffffu;
        if(failure==5)io.words[0x8c4/4]=0xffffffffu;
        if(failure==6)io.words[0x8c8/4]=0xffffffffu;
        if(failure==7)io.words[0x214/4]=0xffffffffu;
        Lunar::DirectInterrupt state;Lunar::SavedInterrupt observed;unsigned irq=0;
        assert(regs.takeDirect(44,108,true,state,irq,observed)==Lunar::DirectResult::capture&&io.writes==0&&!state.pending);
    }
    {Mock io;firmware(io);Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw;
     assert(!regs.configure(44,8)&&io.writes==0);
     io.words[0x8c4/4]=109;assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::invalid&&io.writes==0);
     firmware(io);io.words[0x134/4]|=directBit;assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::invalid&&io.writes==0);
     firmware(io);assert(regs.takeDirect(45,108,true,state,type,raw)==Lunar::DirectResult::invalid&&io.writes==0);
     assert(regs.takeDirect(44,109,true,state,type,raw)==Lunar::DirectResult::invalid&&io.writes==0);}
    {Mock io;firmware(io);Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw,pm;
     assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::success&&type==8);
     assert(raw.valid&&raw.rawPad0==(directCfg|2)&&!raw.host&&raw.rawHost==2&&raw.rawOwn==0&&raw.rawLock==0);
     assert(io.words[0x134/4]==(directBit|2)&&io.words[0x214/4]==2&&io.words[0x8c0/4]==0x80800100);
     const unsigned writes=io.writes;
     assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::invalid&&io.writes==writes);
     assert(regs.capture(44,pm)&&pm.host&&!(pm.pad[0]&(1u<<20)));
     assert(regs.restore(44,pm)&&state.original.pad[0]==directCfg&&!state.original.host);
     assert(regs.restoreDirect(44,state)&&!state.pending);original(io);}
    for(unsigned failedWrite:{1u,2u,3u}) {
        Mock io;firmware(io);io.ignoreWrites=1ull<<failedWrite;
        Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw;
        const auto result=regs.takeDirect(44,108,true,state,type,raw);
        assert(result==(failedWrite==1?Lunar::DirectResult::mask:failedWrite==2?Lunar::DirectResult::ownership:Lunar::DirectResult::configuration));
        assert(raw.valid&&!state.pending);original(io);
    }
    {Mock io;firmware(io);io.ignoreWrites=(1ull<<3)|(1ull<<6);
     Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw;
     assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::configuration&&state.pending&&state.released);
     io.ignoreWrites=0;assert(regs.restoreDirect(44,state)&&!state.pending);original(io);}
    {Mock io;firmware(io);io.inaccessibleAfterWrite=2;
     Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw;
     assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::ownership&&state.pending&&io.writes==2);
     io.inaccessibleAfterWrite=0;assert(regs.restoreDirect(44,state));original(io);}
    for(unsigned failure=0;failure<5;failure++) {
        Mock io;firmware(io);Lunar::Registers<Mock> regs(directTopology,io,0x110);Lunar::DirectInterrupt state;Lunar::SavedInterrupt raw;
        assert(regs.takeDirect(44,108,true,state,type,raw)==Lunar::DirectResult::success);
        if(failure==0)io.words[0x180/4]=1;
        if(failure==1)io.words[0x118/4]=directBit;
        if(failure==2)io.words[0x134/4]&=~directBit;
        if(failure==3)io.words[0x8c4/4]^=0x1000;
        if(failure==4)io.words[0]=0xffffffffu;
        const unsigned writes=io.writes;
        assert(!regs.installedDirect(44,state));
        assert(!regs.restoreDirect(44,state)&&state.pending&&io.writes==writes+(failure==3?1u:0u));
        if(failure==3)assert(!(io.words[0x214/4]&directBit)&&io.words[0x8c4/4]==((0x2400|108)^0x1000));
    }
    {DirectLifecycle m;m.claim();m.unregisterPin();assert(!m.state.pending);original(m.io);}
    {DirectLifecycle m;m.claim();m.stop();assert(!m.state.pending&&!m.unresolved);original(m.io);}
    {DirectLifecycle m;m.claim();m.sleep();assert(m.resume()&&!m.retaken);assert(m.state.pending&&m.registered);
     m.unregisterPin();assert(!m.state.pending);original(m.io,true);}
    {DirectLifecycle m;m.claim();m.sleep();const unsigned writes=m.io.writes;
     m.unregisterPin();assert(m.state.pending&&!m.registered&&m.io.writes==writes);
     m.resume();assert(!m.state.pending);original(m.io,true);}
    // Hibernation: power was removed and the firmware rebuilt its boot state
    // (ACPI-owned direct IRQ, enable set). Resume takes the pad again as at
    // registration (Linux restores PADCFG and HOSTSW_OWN of requested pads).
    {DirectLifecycle m;m.claim();m.sleep();m.io.forbidAccess=false;firmware(m.io);original(m.io);
     assert(!m.regs.restore(44,m.pm)); // Without the re-take, restore refuses an ACPI-owned pad.
     DirectLifecycle h;h.claim();h.sleep();h.io.forbidAccess=false;firmware(h.io);
     assert(h.resume()&&h.retaken&&h.state.pending&&!h.state.released&&h.regs.installedDirect(44,h.state));
     assert((h.io.words[0x134/4]&directBit)&&h.io.words[0x134/4]&2);
     h.unregisterPin();assert(!h.state.pending);original(h.io,true);}
    // A firmware state other than the recorded original is not taken; the pad is left as found.
    for(unsigned change=0;change<3;change++) {
        DirectLifecycle h;h.claim();h.sleep();h.io.forbidAccess=false;firmware(h.io);
        const uint32_t offset=change==0?0x8c4:change==1?0x8c8:0x8c0, flip=change==2?(1u<<20):0x1000;
        h.io.words[offset/4]^=flip;const uint32_t before=h.io.words[offset/4];
        assert(!h.resume()&&!h.retaken&&h.state.pending&&!(h.io.words[0x134/4]&directBit)&&h.io.words[offset/4]==before);
    }
    // A takeover write the hardware ignores is rolled back to the firmware state.
    {DirectLifecycle h;h.claim();h.sleep();h.io.forbidAccess=false;firmware(h.io);
     // Writes after base: quiesce (3 groups x 2), mask (1), then HOSTSW_OWN.
     const unsigned base=h.io.writes;assert(base+8<64);h.io.ignoreWrites=1ull<<(base+8);
     assert(!h.resume()&&!h.retaken&&h.state.pending);original(h.io,true);
     h.io.ignoreWrites=0;h.unregisterPin();assert(!h.state.pending);original(h.io,true);}
    {DirectLifecycle m;m.claim();m.sleep();const unsigned writes=m.io.writes;
     m.stop();assert(m.state.pending&&m.unresolved&&m.io.writes==writes);}
    puts("PASS bounded Surface direct IRQ: exact identity, bounded ACPI level/low resource, actual firmware polarity regression, readback/rollback, original restore, ownership/lock/MMIO refusal");
    puts("PASS direct IRQ LIFECYCLE MODEL with production register transactions: failure/unregister/awake-stop restore, separate PM snapshot, deferred sleep release, explicitly unresolved suspended stop, hibernation re-take of the firmware original only");
}

// Production SharedCommunityInterrupt + Registers<Mock> path on shared IO-APIC
// GSI 14 across 5 INTC105F communities (GPI0, GPI1, GPI3, GPI4, GPI5, #1026).
// Injects unowned peer GSI 14 assertions, two consecutive rising edges before
// workloop service, level mask/unmask register budgets, stray firmware-enabled
// pads, multiple simultaneous wake pads, asleep wake disarm before an edge,
// pre-sleep acknowledged edge preservation, all-ones MMIO reads on peer IRQs,
// and awake-fault recovery through resume.
void sharedCommunityTests() {
    struct Community {
        Mock io;
        Lunar::Registers<Mock> regs;
        Lunar::SharedCommunityInterrupt shared;
        Community():regs(directTopology,io,0x110) {
            for(unsigned g=0;g<directTopology.count;++g) regs.quiesce(g);
            shared.start();
        }
    };
    Community gpi[5];
    // Arm GPI5 (index 4) pin 40 (group 1, bit 15) as rising-edge SAM wake/event,
    // and GPI1 (index 1) pin 44 (group 1, bit 19) as active-low level touch.
    gpi[4].io.words[0x134/4]=1u<<15;
    assert(gpi[4].regs.configure(40,1)&&gpi[4].regs.mask(40,true));
    gpi[4].shared.configurePin(directTopology,40,1);
    gpi[4].shared.setPinEnabled(1,15,true);

    gpi[1].io.words[0x134/4]=1u<<19;
    assert(gpi[1].regs.configure(44,8)&&gpi[1].regs.mask(44,true));
    gpi[1].shared.configurePin(directTopology,44,8);
    gpi[1].shared.setPinEnabled(1,19,true);

    // Fault 1: GPI5 pin 40 asserts shared GSI 14. The 4 peer communities must
    // reject with zero MMIO writes and exact 2*group_count (IS + IE) read budget
    // matching intel_gpio_irq (no REVID read).
    gpi[4].io.words[0x204/4]=1u<<15;
    for(unsigned i=0;i<4;++i) {
        const unsigned r0=gpi[i].io.reads, w0=gpi[i].io.writes;
        assert(!gpi[i].shared.capture(gpi[i].regs));
        assert(gpi[i].io.writes==w0 && gpi[i].io.reads==r0+2*directTopology.count);
    }
    // Two rising edges captured BEFORE the workloop runs must produce two
    // claims, two client dispatches, and zero remaining hardware status.
    assert(gpi[4].shared.capture(gpi[4].regs));
    assert(gpi[4].io.words[0x204/4]==0 && gpi[4].io.words[0x214/4]==(1u<<15));
    gpi[4].io.words[0x204/4]=1u<<15; // second rising edge before first is drained
    assert(gpi[4].shared.capture(gpi[4].regs));
    assert(gpi[4].io.words[0x204/4]==0 && gpi[4].io.words[0x214/4]==(1u<<15));
    uint32_t pending[8]{};
    unsigned edgeDispatches=0;
    assert(gpi[4].shared.hasPending(directTopology.count));
    while(gpi[4].shared.takePending(directTopology.count,pending)) {
        assert(pending[1]==(1u<<15));
        ++edgeDispatches;
        if(edgeDispatches==1) assert(gpi[4].shared.hasPending(directTopology.count));
        gpi[4].shared.finishLevelPin(gpi[4].regs,1,15); // no-op for edge pin
    }
    assert(edgeDispatches==2 && !gpi[4].shared.hasPending(directTopology.count));

    // Pin 0 enabled with a queued edge: unrelated pin operations must never
    // touch group 0 bit 0.
    gpi[0].io.words[0x130/4]=1u;
    assert(gpi[0].regs.configure(0,1)&&gpi[0].regs.mask(0,true));
    gpi[0].shared.configurePin(directTopology,0,1);
    gpi[0].shared.setPinEnabled(0,0,true);
    gpi[0].io.words[0x200/4]=1u;
    assert(gpi[0].shared.capture(gpi[0].regs) && gpi[0].shared.hasPending(directTopology.count));
    unsigned badG=99,badB=99;
    assert(!directTopology.locate(999,badG,badB));
    assert(gpi[0].shared.takePending(directTopology.count,pending) && (pending[0]&1u)==1u);
    gpi[0].shared.clearPin(directTopology,0);
    assert(gpi[0].regs.mask(0,false));

    // Fault 2: GPI1 level-low touch pin 44 holds its pad asserted while workloop
    // service is queued. Filter masks GPI_IE[19] to prevent a GSI 14 level storm.
    gpi[1].io.words[0x204/4]=1u<<19;
    assert(gpi[1].shared.capture(gpi[1].regs));
    assert(gpi[1].io.words[0x204/4]==0 && (gpi[1].io.words[0x214/4]&(1u<<19))==0);
    gpi[1].io.words[0x204/4]=1u<<19; // peripheral keeps asserting while masked
    assert(!gpi[1].shared.capture(gpi[1].regs)); // masked in GPI_IE: no storm
    assert(gpi[1].shared.takePending(directTopology.count,pending) && pending[1]==(1u<<19));
    // Subcase 2a: IOInterruptEventSource client calls disableInterrupt(44) inside callback.
    assert(gpi[1].regs.mask(44,false));
    gpi[1].shared.setPinEnabled(1,19,false);
    gpi[1].shared.finishLevelPin(gpi[1].regs,1,19);
    assert((gpi[1].io.words[0x214/4]&(1u<<19))==0); // stays masked until client re-enables
    // Client finishes I2C read and calls enableInterrupt(44):
    gpi[1].regs.acknowledge(1,1u<<19);
    assert(gpi[1].regs.mask(44,true));
    gpi[1].shared.setPinEnabled(1,19,true);
    // Subcase 2b: direct level callback leaves pin enabled -> finishLevelPin
    // writes GPI_IS W1C + reads/writes GPI_IE only (1 read, 2 writes; no REVID,
    // PAD_OWN or PADCFGLOCK re-reads).
    gpi[1].io.words[0x204/4]=1u<<19;
    assert(gpi[1].shared.capture(gpi[1].regs) && (gpi[1].io.words[0x214/4]&(1u<<19))==0);
    assert(gpi[1].shared.takePending(directTopology.count,pending) && pending[1]==(1u<<19));
    const unsigned levelReads=gpi[1].io.reads, levelWrites=gpi[1].io.writes;
    gpi[1].shared.finishLevelPin(gpi[1].regs,1,19);
    assert((gpi[1].io.words[0x214/4]&(1u<<19))!=0);
    assert(gpi[1].io.reads==levelReads+1 && gpi[1].io.writes==levelWrites+2);

    // Fault 3: firmware leaves stray unowned bit 2 enabled+pending in GPI1 group 1.
    gpi[1].io.words[0x214/4]|=1u<<2;
    gpi[1].io.words[0x204/4]=1u<<2;
    assert(gpi[1].shared.capture(gpi[1].regs));
    assert((gpi[1].io.words[0x214/4]&(1u<<2))==0 && gpi[1].io.words[0x204/4]==0);
    uint32_t claims=0,wake=0,stray=0;
    gpi[1].shared.drainCounters(claims,wake,stray);
    assert(stray==1 && !gpi[1].shared.takePending(directTopology.count,pending));

    // Fault 4: Pre-sleep acknowledged edge survives enterSleep() until drained,
    // GPI0..GPI3 sleep with no wake pad (MMIO forbidden), and GPI5 sleeps with
    // BOTH SAM pin 40 (bit 15) and Power Button pin 28 (bit 3) armed (0x8008).
    gpi[4].io.words[0x204/4]=1u<<15;
    assert(gpi[4].shared.capture(gpi[4].regs)); // edge acknowledged right before sleep
    const uint32_t noWake[8]{};
    for(unsigned i=0;i<4;++i) {
        gpi[i].shared.enterSleep(noWake);
        gpi[i].shared.clearActiveState();
        gpi[i].io.forbidAccess=true;
        assert(!gpi[i].shared.capture(gpi[i].regs));
    }
    const uint32_t bothWake[8]={0,(1u<<15)|(1u<<3),0,0,0,0,0,0};
    gpi[4].io.words[0x214/4]=(1u<<15)|(1u<<3);
    gpi[4].shared.enterSleep(bothWake);
    // Pre-sleep edge is drained before clearActiveState():
    assert(gpi[4].shared.takePending(directTopology.count,pending) && pending[1]==(1u<<15));
    gpi[4].shared.clearActiveState();
    assert(!gpi[4].shared.capture(gpi[4].regs) && gpi[4].io.words[0x214/4]==((1u<<15)|(1u<<3)));
    // SAM pin 40 fires first while asleep: masks bit 15 ONLY, leaving Power Button bit 3 enabled!
    gpi[4].io.words[0x204/4]=1u<<15;
    assert(gpi[4].shared.capture(gpi[4].regs));
    assert(gpi[4].io.words[0x214/4]==(1u<<3));
    uint32_t wakeStatus=0;
    assert(gpi[4].regs.wakePending(40,wakeStatus) && (wakeStatus&(1u<<15))!=0);
    // Power Button pin 28 subsequently fires before resume: masks bit 3 while preserving both IS bits!
    gpi[4].io.words[0x204/4]|=1u<<3;
    assert(gpi[4].shared.capture(gpi[4].regs));
    assert(gpi[4].io.words[0x214/4]==0);
    assert(gpi[4].regs.wakePending(40,wakeStatus) && gpi[4].regs.wakePending(SurfacePowerWake::pin,wakeStatus));
    gpi[4].shared.drainCounters(claims,wake,stray);
    assert(wake==2);

    // Fault 5: Disarming the last wake pad during sleep (while hardware GPI_IE
    // disable is deferred until resume) must still mask GPI_IE on a rising edge.
    gpi[4].shared.beginResume();
    for(unsigned g=0;g<directTopology.count;++g) gpi[4].regs.quiesce(g);
    gpi[4].shared.configurePin(directTopology,40,1);
    gpi[4].shared.setPinEnabled(1,15,true);
    gpi[4].shared.finishResume(true);
    const uint32_t samOnlyWake[8]={0,1u<<15,0,0,0,0,0,0};
    gpi[4].io.words[0x214/4]=1u<<15;
    gpi[4].shared.enterSleep(samOnlyWake);
    gpi[4].shared.clearActiveState();
    // Software disarm/unregister while asleep clears software client state without MMIO:
    gpi[4].shared.clearPin(directTopology,40);
    gpi[4].io.words[0x204/4]=1u<<15; // rising edge arrives before resume
    assert(gpi[4].shared.capture(gpi[4].regs));
    assert((gpi[4].io.words[0x204/4]&gpi[4].io.words[0x214/4])==0);

    // Fault 6: All-ones MMIO on a peer IRQ does not fault or disarm the community,
    // and an awake MMIO fault recovered via configured image restores hardware
    // and software enable parity.
    gpi[4].shared.beginResume();
    for(unsigned g=0;g<directTopology.count;++g) gpi[4].regs.quiesce(g);
    assert(gpi[4].regs.configure(40,1));
    Lunar::SavedInterrupt configuredSam{};
    assert(gpi[4].regs.capture(40,configuredSam) && gpi[4].regs.mask(40,true));
    gpi[4].shared.configurePin(directTopology,40,1);
    gpi[4].shared.setPinEnabled(1,15,true);
    gpi[4].shared.finishResume(true);

    // 6a: Transient all-ones read on peer IRQ writes nothing and keeps pin 40 live.
    const uint32_t savedIe=gpi[4].io.words[0x214/4];
    gpi[4].io.words[0x210/4]=0xffffffffu;
    const unsigned writesBeforePeerFault=gpi[4].io.writes;
    assert(!gpi[4].shared.capture(gpi[4].regs) && gpi[4].io.writes==writesBeforePeerFault);
    gpi[4].io.words[0x210/4]=0;
    assert(gpi[4].io.words[0x214/4]==savedIe);
    gpi[4].io.words[0x204/4]=1u<<15;
    assert(gpi[4].shared.capture(gpi[4].regs) && gpi[4].shared.takePending(directTopology.count,pending));

    // 6b: Awake fault (enterFault) without sleep snapshot, followed by PM-on
    // quiesce + restore from configuredSam + mask(40, true) + finishResume.
    struct RecoveryClient { int target=1; unsigned type=1; bool enabled=true; Lunar::SavedInterrupt saved{}, configured{}; };
    RecoveryClient rc; rc.configured=configuredSam;
    gpi[4].shared.enterFault();
    assert(Lunar::recordWhileAsleep(rc,false,true,rc.configured.valid));
    gpi[4].shared.beginResume();
    for(unsigned g=0;g<directTopology.count;++g) gpi[4].regs.quiesce(g);
    assert(gpi[4].io.words[0x214/4]==0);
    if(!rc.saved.valid && rc.configured.valid) rc.saved=rc.configured;
    assert(gpi[4].regs.restore(40,rc.saved));
    gpi[4].regs.acknowledge(1,1u<<15);
    assert(rc.enabled && gpi[4].regs.mask(40,true));
    rc.saved.valid=false;
    gpi[4].shared.configurePin(directTopology,40,rc.type);
    gpi[4].shared.setPinEnabled(1,15,rc.enabled);
    gpi[4].shared.finishResume(true);
    gpi[4].io.words[0x204/4]=1u<<15;
    assert(gpi[4].shared.capture(gpi[4].regs) && gpi[4].shared.takePending(directTopology.count,pending) && pending[1]==(1u<<15));

    puts("PASS shared GSI 14 filter: peer IS/IE-only budget, multi-edge preservation, level unmask budget, stray mask, independent multi-wake + asleep-disarm safety, pre-sleep edge drain, and awake-fault recovery");
}
}
int main() {
    powerButtonWake();
    directTests();
    sharedCommunityTests();
    // Worked GPI5 example from the saved Surface DSDT, local pin40 is group1 bit15.
    Lunar::Topology t{0xd0,0x110,0x130,0x200,0x210,16,3,{{25,0x600},{24,0x790},{18,0x910}}};
    assert(t.valid(65536,0x110,0x600));
    unsigned g=99,b=99;assert(t.locate(40,g,b)&&g==1&&b==15);
    assert(!t.locate(-1,g,b)&&!t.locate(67,g,b));assert(t.locate(66,g,b)&&g==2&&b==17);
    uint32_t mask=0;assert(t.ownership(1,15,0x110,mask)==0x170&&mask==7);
    assert(t.ownership(1,15,0x100,mask)==0xe4&&mask==0xf0000000);
    assert(t.ownership(1,16,0x100,mask)==0xe8&&mask==15);
    for(uint32_t rev:{0u,0xffffu}) assert(!t.valid(65536,rev,0x600));
    assert(!t.valid(65536,0x110,0));assert(!t.valid(0x900,0x110,0x600));
    auto bad=t;bad.count=9;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.groups[1].offset=0x610;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.groups[0].count=33;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.stride=8;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.own=0xfffffffc;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.enable=bad.status;assert(!bad.valid(65536,0x110,0x600));
    bad=t;bad.host=0x600;assert(!bad.valid(65536,0x110,0x600));
    Mock io;Lunar::Registers<Mock> regs(t,io,0x110);
    io.words[0x170/4]=1;assert(!regs.usable(40));io.words[0x170/4]=0;
    io.words[0x118/4]=1u<<15;assert(!regs.usable(40));io.words[0x118/4]=0;
    assert(regs.usable(40));
    // intel_gpio_set_gpio_mode clears PMODE (13:10), GPIROUTIOXAPIC/SCI/SMI/NMI (20:17), and GPIORXDIS (9).
    io.words[0x880/4]=(1u<<20)|(1u<<19)|(1u<<10)|(1u<<9);
    // Generic configuration NEVER takes ACPI ownership, including APIC-routed pads.
    {uint32_t saved=io.words[0x880/4];io.words[0x880/4]=saved&~(1u<<20);
     unsigned w=io.writes;io.words[0x134/4]=0;assert(!regs.configure(40,8)&&io.writes==w);
     io.words[0x880/4]=saved;assert(!regs.configure(40,8)&&io.writes==w&&io.words[0x134/4]==0);}
    io.words[0x134/4]=0x8000;
    assert(regs.configure(40,8));assert(io.words[0x880/4]==0x00800100);assert(io.words[0x134/4]==0x8000);
    unsigned writes=io.writes;
    for(unsigned type:{1u,2u,3u,4u,8u}) assert(regs.configure(40,type));
    for(unsigned type:{0u,5u,6u,7u,9u}) assert(!regs.configure(40,type));
    io.words[0x214/4]=2;assert(regs.mask(40,true));assert(io.words[0x214/4]==0x8002);
    io.words[0x204/4]=0x8006;assert(regs.pending(1,0x8000)==0x8000);
    regs.acknowledge(1,0x8000);assert(io.lastOffset==0x204&&io.lastValue==0x8000);assert(io.words[0x204/4]==6);
    assert(regs.mask(40,false)&&io.words[0x214/4]==2);
    io.words[0x208/4]=~0u;io.words[0x218/4]=~0u;assert(regs.pending(2,~0u)==0x3ffff);
    // intel_gpio_irq_init: quiesce masks all and clears all valid status bits.
    regs.quiesce(2);assert(io.words[0x218/4]==0&&io.lastOffset==0x208&&io.lastValue==0x3ffff);
    // Stray: enabled+pending without a client is masked and cleared; registered bits untouched.
    io.words[0x218/4]=0x5;io.words[0x208/4]=0x7;assert(regs.stray(2,0x1)==0x4&&io.words[0x218/4]==0x1);
    writes=io.writes;assert(!regs.mask(67,true)&&!regs.configure(-1,1)&&writes==io.writes);
    bool high=false;
    io.words[0x880/4]=2;writes=io.writes;
    assert(regs.input(40,high)&&high&&writes==io.writes);
    io.words[0x880/4]=0;assert(regs.input(40,high)&&!high);
    io.words[0x880/4]=1u<<9;high=true;assert(!regs.input(40,high)&&high);
    io.words[0x880/4]=0;io.words[0x170/4]=1;assert(!regs.input(40,high));
    io.words[0x170/4]=0;assert(!regs.input(-1,high)&&!regs.input(256,high));
    Mock old; old.words[0]=0x100u<<16;Lunar::Registers<Mock> legacy(t,old,0x100);old.words[0xe4/4]=0x01000000;
    assert(legacy.usable(40)&&!legacy.usable(39));
    // PM literals: only owned pin40 may change; pin41/group neighbours are firmware state.
    io.words[0x880/4]=0x00900102;io.words[0x884/4]=0x12345678;io.words[0x888/4]=0xabcdef;
    io.words[0x890/4]=0xfedcba98;io.words[0x214/4]=0x18002;io.words[0x134/4]=0x18000;
    Lunar::SavedInterrupt saved;assert(regs.capture(40,saved));
    assert(saved.valid&&saved.pad[0]==0x00900100&&saved.pad[1]==0x12345678&&saved.pad[2]==0xabcdef&&saved.host);
    assert(regs.mask(40,false)&&io.words[0x214/4]==0x10002);
    io.words[0x880/4]=0;io.words[0x884/4]=0;io.words[0x888/4]=0;io.words[0x134/4]=0x18001;
    assert(regs.restore(40,saved));
    assert(io.words[0x880/4]==0x00900100&&io.words[0x884/4]==0x12345678&&io.words[0x888/4]==0xabcdef);
    assert(io.words[0x890/4]==0xfedcba98&&io.words[0x134/4]==0x18001&&io.words[0x214/4]==0x10002);
    assert(regs.mask(40,true)&&io.words[0x214/4]==0x18002);
    // Ownership or configuration-lock handoff during sleep forbids every restore write.
    writes=io.writes;io.words[0x170/4]=1;assert(!regs.restore(40,saved)&&io.writes==writes);
    io.words[0x170/4]=0;io.words[0x118/4]=0x8000;assert(!regs.restore(40,saved)&&io.writes==writes);
    io.words[0x118/4]=0;io.words[0x134/4]&=~0x8000u;
    assert(!regs.restore(40,saved)&&io.writes==writes); // HOSTSW handoff is not reacquired by PM.
    io.words[0x134/4]|=0x8000u;saved.valid=false;assert(!regs.restore(40,saved)&&io.writes==writes);
    puts("PASS PM mock: RX-state exclusion, pad0/1/2 restore, individual host/mask preservation, ownership/lock refusal");
    puts("PASS topology bounds, malformed topology, revision ownership, lock, routing, all IRQ types, masks, W1C, legacy ownership");
    {
        // Asleep enable/disable bookkeeping used by BigSurfGPIO::enableInterrupt/disableInterrupt.
        struct C {void *target;unsigned type;bool enabled;Lunar::SavedInterrupt saved;};
        int owner=0;C c{&owner,1,false,{}};c.saved.valid=true;
        assert(Lunar::recordWhileAsleep(c,false,true)&&c.enabled);
        assert(Lunar::recordWhileAsleep(c,false,false)&&!c.enabled);
        assert(!Lunar::recordWhileAsleep(c,true,true)&&!c.enabled);   // stopped controller
        c.saved.valid=false;assert(!Lunar::recordWhileAsleep(c,false,true)&&!c.enabled); // no image: resume would not restore it
        assert(Lunar::recordWhileAsleep(c,false,false));               // a disable needs no image
        C none{nullptr,1,true,{}};none.saved.valid=true;assert(!Lunar::recordWhileAsleep(none,false,true));
        C untyped{&owner,0,false,{}};untyped.saved.valid=true;assert(!Lunar::recordWhileAsleep(untyped,false,true));
        puts("PASS asleep enable/disable recorded for the resume restore");
    }
}
