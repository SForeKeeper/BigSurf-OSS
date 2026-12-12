// SPDX-License-Identifier: MIT
// Register-operation budgets from the over-validation audit (PLAN-46 chunk 1).
// Measured only through Memory::operations, Trace and Clock::waits.
// One C10 PHY transaction (intel_cx0_phy.c): begin() checks the lease once and
// programs both message timers; a read is 6R+5W and a committed write 7R+5W
// (pending, response RMW, command, ACK, response RMW, reset, reset poll, RMW).
template<class F> static void c10Budgets(const char *suffix,F withLease) {
    test(std::string("budget_c10_begin")+suffix,[=]{withLease([](Registers &r,unsigned &operations,C10MessageLease &lease,const unsigned *checks) {
        Clock c;C10MessageBus bus(r,c,lease,profile());const auto before=operations;const auto leases=checks?*checks:0;
        IS(bus.begin(),Ok);CHECK(operations-before<=4 && (!checks || *checks-leases==1));
    });});
    test(std::string("budget_c10_phy_read")+suffix,[=]{withLease([](Registers &r,unsigned &operations,C10MessageLease &lease,const unsigned *checks) {
        Clock c;C10MessageBus bus(r,c,lease,profile());IS(bus.begin(),Ok);
        const auto before=operations;const auto leases=checks?*checks:0;uint8_t value=0;
        IS(bus.read(0,0x123,value),Ok);CHECK(operations-before<=11 && (!checks || *checks==leases));
    });});
    test(std::string("budget_c10_phy_write_committed")+suffix,[=]{withLease([](Registers &r,unsigned &operations,C10MessageLease &lease,const unsigned *checks) {
        Clock c;C10MessageBus bus(r,c,lease,profile());IS(bus.begin(),Ok);
        const auto before=operations;const auto leases=checks?*checks:0;
        IS(bus.write(0,0x123,0x5a,true),Ok);CHECK(operations-before<=12 && (!checks || *checks==leases));
    });});
}
// The inherited-plane redirect arms one PLANE_SURF write; its latch check reads PLANE_SURFLIVE once.
static void flipBudgets() {
    test("budget_flip",[]{
        Clock c;PlaneMemory r(1,c);ScanoutLease lease;lease.result=Status::Busy;InheritedPlane plane(r,c,lease,1);
        const auto before=r.operations;IS(plane.flip(0x8000000),Ok);
        CHECK(r.operations-before==1 && r.trace.writes(0x7119c)==1 && r.data[0x7119c]==0x8000000);
    });
    test("budget_flip_poll",[]{
        Clock c;PlaneMemory r(0,c);ScanoutLease lease;InheritedPlane plane(r,c,lease,0);
        IS(plane.flip(0x8000000),Ok);uint32_t live=0;
        auto before=r.operations;IS(plane.live(live),Ok); // before the vblank: the old surface
        CHECK(r.operations-before==1 && r.trace.reads(0x701ac)==1 && live==0x800000);
        c.elapsed=100;before=r.operations;IS(plane.live(live),Ok); // latched
        CHECK(r.operations-before==1 && live==0x8000000 && r.trace.writes(0x7019c)==1);
        r.failAt=r.operations+1;IS(plane.live(live),IO); // an MMIO fault is returned, not retried
    });
}
static void budgetTests() {
    flipBudgets();
    c10Budgets("",[](void (*body)(Registers &,unsigned &,C10MessageLease &,const unsigned *)) {
        NativeModel r;Lease lease;body(r,r.operations,lease,&lease.portChecks);
    });
    test("budget_display_ready",[]{
        CoreFixture f;IS(f.owner.open(),Ok);const auto before=f.registers.operations;
        IS(f.owner.displayReady(),Ok);CHECK(f.registers.operations-before<=22);
    });
    test("budget_core_tokens_zero_mmio",[]{
        CoreFixture f;IS(f.owner.open(),Ok);DisplayCoreUse port{},policy{};
        IS(f.owner.retainPort(C10Port::A,port),Ok);IS(f.owner.retainPolicy(policy),Ok);
        const auto before=f.registers.operations;
        IS(f.owner.portReady(C10Port::A,port),Ok);IS(f.owner.policyReady(policy),Ok);
        CHECK(f.registers.operations==before);
        for(auto token:{port,policy})IS(f.owner.releaseUse(token),Ok);IS(f.owner.close(),Ok);
    });
    // Multi-pipe Xe2LPD DDB observation (#626): readGlobalDdb across all three present Xe2LPD pipes (PIPE_A on
    // DBUF_S1|S2 [0, 2048), PIPE_B on DBUF_S3 [2048, 3072), PIPE_C on DBUF_S4 [3072, 4096)) stays within two stability
    // passes plus power rechecks with zero register writes.
    test("budget_multi_pipe_ddb_observation",[]{
        GlobalMemory r(7,7);Clock delay;InheritedPower power(r,delay);IS(power.acquire(7),Ok);
        r.data[0x7027c]=0x07ff0000;r.data[0x7127c]=0x03ff0000;r.data[0x7227c]=0x07ff0400;
        r.trace.events.clear();
        const auto before=r.operations;
        GlobalDdb ddb{};IS(readGlobalDdb(r,power,ddb),Ok);
        CHECK(ddb.activePipes==7 && ddb.usedSlices==0xfU && r.operations-before<=160 &&
              std::none_of(r.trace.events.begin(),r.trace.events.end(),[](Event e){return e.kind=='W';}));
    });
}
