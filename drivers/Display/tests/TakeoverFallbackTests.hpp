// SPDX-License-Identifier: MIT
// DisplayEarly's claim and reclaim run on the register double. The injected hardware outcomes are the ones xe
// teardown can leave behind: a disabled pipe, changed timing, a zeroed inherited plane and DDB/watermarks, or a
// failed MMIO window. A dark verdict makes BigSurfXe write its one-boot guard and request a bounded restart.
static void takeoverFixture(Memory &m,uint8_t pipe) {
    const uint32_t step=uint32_t(pipe)*0x1000;
    const uint32_t timing[]={0x60000,0x60004,0x60008,0x6000c,0x60010,0x60014,0x6001c};
    for(unsigned i=0;i<7;++i)m.data[timing[i]+step]=0x0bb70b3fU+i; // 3000 total, 2880 active
    m.data[0x70008+step]=0xc0000000U;                                // TRANSCONF enabled, active
    for(uint32_t offset=0x70180;offset<0x70280;offset+=4)m.data[offset+step]=offset^0x12340000U;
}
static void zeroPlane(Memory &m,uint8_t pipe) {
    for(uint32_t offset=0x70180;offset<0x70280;offset+=4)m.data[offset+uint32_t(pipe)*0x1000]=0;
}
static void takeoverFallbackTests() {
    test("takeover_claim_reads_once_and_freezes_the_inherited_fallback",[]{
        Memory m;takeoverFixture(m,0);TakeoverGate gate(m);
        CHECK(gate.nativeAllowed() && gate.state()==TakeoverState::Native); // the inherited fallback is available before xe owns display
        IS(gate.claim(0,0x1000000),Ok);
        CHECK(!gate.nativeAllowed() && gate.state()==TakeoverState::Claimed); // xe owns display until reclaim decides the boot outcome
        CHECK(m.operations==takeoverTimingWords+takeoverPlaneWords && !m.trace.writes(0x7019c));
        for(const auto &event:m.trace.events)CHECK(event.kind=='R');
        CHECK(gate.anchor().plane[takeoverPlaneWords-1]==(0x70180U^0x12340000U) && gate.anchor().surface==0x1000000);
        IS(gate.claim(0,0x1000000),Busy);CHECK(m.operations==takeoverTimingWords+takeoverPlaneWords);
        Memory n;TakeoverGate early(n);ReclaimVerdict verdict=ReclaimVerdict::Rewritten;
        IS(early.reclaim(verdict),NotReady);CHECK(verdict==ReclaimVerdict::None && !n.operations && early.nativeAllowed());
        IS(early.claim(4,0x1000000),Invalid);IS(early.claim(0,0x1000800),Invalid);IS(early.claim(0,0),Invalid);
        CHECK(!n.operations && early.state()==TakeoverState::Native);
    });
    test("takeover_claim_read_failure_keeps_the_inherited_fallback",[]{
        Memory m;takeoverFixture(m,0);m.failAt=9;TakeoverGate gate(m);
        IS(gate.claim(0,0x1000000),IO);CHECK(gate.nativeAllowed() && gate.state()==TakeoverState::Native);
    });
    test("takeover_reclaim_pipe_running_rewrites_plane_1_to_the_ram_binding",[]{
        for(uint8_t pipe:{uint8_t(0),uint8_t(1)}) {
            Memory m;takeoverFixture(m,pipe);TakeoverGate gate(m);IS(gate.claim(pipe,0x2540000),Ok);
            const uint32_t step=uint32_t(pipe)*0x1000;
            zeroPlane(m,pipe); // xe's sanitize disabled the plane it did not adopt
            const auto before=m.trace.events.size();m.operations=0;ReclaimVerdict verdict{};
            IS(gate.reclaim(verdict),Ok);
            CHECK(verdict==ReclaimVerdict::Rewritten && gate.state()==TakeoverState::Reclaimed && gate.nativeAllowed());
            // Budget: TRANSCONF + 7 timing reads, 16 plane writes, PLANE_SURF last.
            CHECK(m.operations==1+takeoverTimingWords+takeoverPlaneWords+1);
            CHECK(m.trace.events[before].kind=='R' && m.trace.events[before].address==0x70008+step);
            const auto &last=m.trace.events.back();
            CHECK(last.kind=='W' && last.address==0x7019c+step && last.value==0x2540000 && m.data[0x7019c+step]==0x2540000);
            CHECK(m.trace.events[m.trace.events.size()-2].address==0x70180+step); // PLANE_CTL before SURF
            for(uint32_t offset:{0x70188U,0x70190U,0x701a4U,0x70240U,0x70254U,0x70268U,0x7027cU,0x70180U})
                CHECK(m.data[offset+step]==(offset^0x12340000U));
            CHECK(!m.data[0x70260+step] && !m.data[0x70274+step]); // no register Linux does not write here
            IS(gate.reclaim(verdict),NotReady);IS(gate.claim(pipe,0x1000000),Busy);
        }
    });
    test("takeover_reclaim_pipe_off_or_retimed_is_dark_without_writes",[]{
        for(unsigned fault=0;fault<4;++fault) {
            Memory m;takeoverFixture(m,0);TakeoverGate gate(m);IS(gate.claim(0,0x1000000),Ok);
            if(fault==0)m.data[0x70008]=0;              // pipe off
            if(fault==1)m.data[0x6000c]=0x07ff0b3fU;    // VTOTAL changed: xe ran a modeset
            if(fault==2)m.data[0x6001c]=0x0b3f077fU;    // PIPESRC changed
            if(fault==3)m.failAt=m.operations+2;        // MMIO lost after TRANSCONF
            ReclaimVerdict verdict{};const auto status=gate.reclaim(verdict);
            CHECK(gate.state()==TakeoverState::Dark && !gate.nativeAllowed());
            CHECK(status==(fault==3?Status::IO:Status::Ok));
            CHECK(verdict==(fault==0?ReclaimVerdict::PipeOff:fault==3?ReclaimVerdict::None:ReclaimVerdict::TimingChanged));
            for(const auto &event:m.trace.events)CHECK(event.kind!='W');
            IS(gate.reclaim(verdict),NotReady);
        }
    });
}
