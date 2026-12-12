// PCIe cases share the NHI and router config-space double with boot and DP
// discovery. The CM still walks a physical hotplug and allocates real paths.
struct PciDomain : DisplayDomain {
    PciDomain() { protocols = Pcie; }
    bool connect(uint64_t approved = 0xabcdef0012345678ULL) {
        return live().connectPci(d, protocols, d.epoch, [&](uint64_t uid) { return uid == approved; });
    }
    void addNestedEnclosure() {
        d.addDownstream(3, 3);
        for (unsigned off : {1U, 2U, 3U, 4U, 5U, 0x10U}) d.reg(3, 7, 1, off) = d.reg(0, 8, 1, off);
        d.reg(3, 7, 1, 3) = 7U << 20;
    }
    void assertEmpty() {
        assert(!live().tunnelCount && !live().hopCount);
        for (auto &entry : d.config) {
            const auto &addr = entry.first;
            if ((!d.childGone || !std::get<0>(addr)) && std::get<2>(addr) == TB_CFG_HOPS &&
                !(std::get<3>(addr) & 1))
                assert(!(entry.second >> 31));
        }
        assert(!(d.reg(0, 8, 1, 0x10) & ADP_PCIE_CS_0_PE));
        if (!d.childGone) assert(!(d.reg(3, 8, 1, 0x10) & ADP_PCIE_CS_0_PE));
    }
};

// A configured UID and the platform PCIe grant are independently required.
// Losing either condition at admission produces no path writes.
void pciAdmission() {
    PciDomain domain;
    assert(domain.refresh() && domain.connect(123));
    domain.protocols = 0;
    assert(domain.connect());
    domain.assertEmpty();
    assert(domain.d.pciEnables.empty());
}

// Firmware's boot PCI chain supplies UIDs. Replacing a router at the same
// route or attaching a DP-only sibling does not extend that approval set.
void pciInheritedUid() {
    HotplugDomain domain(true, false, true);
    auto &f = domain.fabric[domain.active];
    BootFabric::PciApprovals ids {};
    ids.capture(f);
    assert(ids.count == 1 && ids.contains(0xabcdef0012345678ULL));
    assert(!ids.contains(0xabcdef0012345679ULL));
    assert(f.connectPci(domain.d, Pcie, 0, [&](uint64_t id) { return ids.contains(id); }));
    assert(f.tunnelCount == 1 && f.tunnels[0].boot && !f.tunnels[0].created && domain.d.pciEnables.empty());
}

// A firmware-programmed tunnel between two docks may have no root path.
// Adopting that configuration cannot authorize opening the missing path.
void pciLocalBootApproval() {
    PciDomain domain;
    auto &d = domain.d;
    domain.addNestedEnclosure();
    assert(domain.refresh());
    auto &live = domain.live();
    assert(live.connectPci(d, Pcie, d.epoch, [](uint64_t) { return true; }) && live.tunnelCount == 2);
    BootFabric inherited {};
    BootOrigins origins {};
    assert(d.adopt(inherited));
    origins.classify(inherited, {}, true);
    BootFabric::PciApprovals connected {};
    connected.capture(inherited);
    assert(connected.count == 2);

    d.reg(0, 8, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    d.reg(3, 8, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    for (unsigned n = 0; n < live.tunnels[0].paths; ++n) {
        const auto &path = live.tunnels[0].path[n];
        for (unsigned k = 0; k < path.count; ++k) {
            const auto &hop = live.hops[path.first+k];
            d.reg(unsigned(live.routers[hop.in >> 6].route), hop.in & 63, TB_CFG_HOPS, 2 * hop.inId) = 0;
        }
    }
    assert(d.adopt(inherited));
    origins = {};
    origins.classify(inherited, {}, true);
    BootFabric::PciApprovals isolated {};
    isolated.capture(inherited);
    assert(inherited.tunnelCount == 1 && inherited.tunnels[0].boot && !isolated.count);
    const auto writes = d.pciEnables.size();
    assert(inherited.connectPci(d, Pcie, d.epoch, [&](uint64_t uid) { return isolated.contains(uid); }));
    assert(d.pciEnables.size() == writes && !(d.reg(0, 8, 1, 0x10) & ADP_PCIE_CS_0_PE));
}

void pciPaths(bool preferences) {
    PciDomain domain;
    auto &d = domain.d;
    d.bufferTable = preferences;
    assert(domain.refresh());
    // USB4 protocol ingress has vendor-owned credit and IFC fields.
    d.reg(0, 8, 0, 16) = d.reg(3, 8, 0, 16) = 5U << 17;
    assert(domain.connect());
    auto &f = domain.live();
    assert(f.tunnelCount == 1 && f.hopCount == 4 && f.tunnels[0].paths == 2);
    assert(f.tunnels[0].created && !f.tunnels[0].boot && !f.unfinishedTunnel());
    const std::vector<std::pair<unsigned, bool>> enable = {{3, true}, {0, true}};
    assert(d.pciEnables == enable);
    const std::vector<Address> order = {{0, 8, TB_CFG_HOPS, 16}, {3, 1, TB_CFG_HOPS, 16},
                                        {3, 8, TB_CFG_HOPS, 16}, {0, 3, TB_CFG_HOPS, 16}};
    assert(d.displayHopWrites == order);
    for (unsigned i = 0; i < 4; ++i) {
        const auto &h = f.hops[i];
        unsigned r = unsigned(f.routers[h.in >> 6].route), p = h.in & 63;
        uint32_t lo = d.reg(r, p, 0, 16), hi = d.reg(r, p, 0, 17);
        assert(h.inId == 8 && h.outId == 8 && (lo >> 31));
        assert(((lo >> 11) & 63) == (h.out & 63));
        assert((hi & 15) == 1 && ((hi >> 8) & 7) == 3);
        assert(bool(hi & (1U << 25)) == !(i & 1));
        assert(bool(hi & (1U << 24)) == bool(i & 1));
        assert(((lo >> 17) & 127) == ((i & 1) ? preferences ? 8U : 32U : 5U));
    }
    assert((f.port(8).cs0 & f.port(72).cs0 & ADP_PCIE_CS_0_PE) != 0);
    // Another consumer forces adoption to rediscover the live PCIe paths.
    d.event(3, 5, false);
    assert(domain.refresh() && domain.connect() && domain.live().tunnels[0].created);
    assert(d.pciEnables.size() == 2 && d.displayHopWrites.size() == 4);
    domain.unplug();
    assert(domain.refresh());
    domain.assertEmpty();
    assert(d.pciEnables.back() == std::make_pair(0U, false));
}

// The second endpoint accepts PE but all four replies are lost. Retire
// DOWN, then UP, then both paths. A subsequent approval can reuse the IDs.
void pciLostEnable() {
    PciDomain domain;
    domain.d.losePciDownReplies = 4;
    assert(domain.refresh() && !domain.connect());
    domain.assertEmpty();
    auto &writes = domain.d.pciEnables;
    assert(writes.size() == 7 && writes[5] == std::make_pair(0U, false) &&
           writes[6] == std::make_pair(3U, false));
    assert(domain.connect() && domain.live().hopCount == 4);
}

// An unplug while enabling UP leaves a receipt until the next attachment
// inventory. No transaction may be sent to the departed router.
void pciUnplugOnEnable() {
    PciDomain domain;
    domain.d.unplugOnPciUp = true;
    assert(domain.refresh() && !domain.connect() && domain.live().unfinishedTunnel());
    assert(domain.refresh());
    domain.assertEmpty();
}

// LTSSM is still training from an earlier link. The 500-ms Detect
// deadline expires before enabling a hop or either protocol endpoint.
void pciDetectTimeout() {
    PciDomain domain;
    assert(domain.refresh());
    domain.d.reg(3, 8, 1, 0x10) |= 1U << 25;
    unsigned start = domain.d.clockMs;
    assert(!domain.connect() && domain.d.clockMs - start == 500);
    domain.assertEmpty();
    assert(domain.d.pciEnables.empty() && domain.d.displayHopWrites.empty());
}

// The child lane has fewer than six credits after control and occupied NFC.
// Admission fails before the first path write.
void pciCreditExhaustion() {
    PciDomain domain;
    domain.d.bufferTable = true;
    assert(domain.refresh());
    domain.d.reg(3, 1, 1, ADP_CS_4) = (19U << 20) | 12;
    assert(!domain.connect());
    domain.assertEmpty();
    assert(domain.d.displayHopWrites.empty());
}

// The platform grants new PCIe only. Boot DP still owns NFC and the AUX
// ingress credits on this lane, leaving too few for a new PCIe path.
void pciPreservesInheritedAuxCredits() {
    HotplugDomain domain(true);
    auto &d = domain.d;
    d.display = true;
    d.bufferTable = true;
    d.reg(0, 8, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    d.reg(3, 8, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    d.reg(3, 1, 1, ADP_CS_4) = (21U << 20) | 12;
    auto &f = domain.fabric[0];
    assert(d.adopt(f) && f.tunnelCount == 1 && f.tunnels[0].dp);
    assert(!f.connectPci(d, Pcie, d.epoch, [](uint64_t) { return true; }));
    assert(f.tunnelCount == 1 && d.pciEnables.empty() && d.displayHopWrites.empty());
}

// Both routers support v2 on a Gen4 link. On unplug only the surviving
// endpoint can clear EE; its unrelated encapsulation bits must be retained.
void pciEncapsulation() {
    PciDomain domain;
    assert(domain.refresh());
    auto &f = domain.live();
    f.routers[0].version = f.routers[1].version = 2;
    f.routers[1].ports[1].speed = LANE_ADP_CS_1_CURRENT_SPEED_GEN4;
    auto &d = domain.d;
    d.reg(0, 8, 1, 0x11) = d.reg(3, 8, 1, 0x11) = 0x100;
    assert(domain.connect());
    assert(d.reg(0, 8, 1, 0x11) == 0x101 && d.reg(3, 8, 1, 0x11) == 0x101);
    domain.unplug();
    assert(domain.refresh() && d.reg(0, 8, 1, 0x11) == 0x100);
    domain.assertEmpty();
}

// The v2 boot path's parent EE survives a surprise unplug until the CM
// retires it. The next occupant need not support Gen4 encapsulation.
void pciRetiresAdoptedEncapsulation() {
    FabricDevice d;
    for (unsigned route : {0U, 3U}) {
        d.reg(route, 0, TB_CFG_SWITCH, 4) = 0x40001000;
        d.reg(route, route ? 5 : 6, TB_CFG_PORT, 0x10) &= ~0xc0000000U;
        d.reg(route, 8, TB_CFG_PORT, 0x11) = 0x101;
    }
    BootFabric boot {}, next {};
    assert(d.adopt(boot) && boot.tunnelCount == 1 && boot.tunnels[0].encapsulationWrites == 3);
    assert(d.pciEnables.empty() && d.reg(0, 8, TB_CFG_PORT, 0x11) == 0x101);
    d.hotplug = true;
    d.childGone = true;
    d.reg(0, 3, TB_CFG_PORT, 0x11) = 7U << 26;
    d.event(0, 3, true);
    d.epoch = d.nhi.ctl.attachmentChanges;
    BootFabric::Changes::Started started {};
    assert(next.refresh(d, d.nhi.ctl.root, 0, d.nhi.ctl.plugs, 0, &boot, Pcie, started));
    assert(!next.tunnelCount && d.reg(0, 8, TB_CFG_PORT, 0x11) == 0x100);
}

// The already occupied DOWN of connector zero cannot serve connector one.
// USB4 selects by primary ordinal and never borrows the idle sibling.
void pciMappedAdapter() {
    PciDomain domain;
    assert(domain.refresh());
    auto &f = domain.live();
    auto &sw = f.routers[0];
    sw.maxPort = 9;
    sw.ports[9] = sw.ports[8];
    sw.ports[1] = sw.ports[3];
    assert(f.pciDown(1) == 8 && f.pciDown(3) == 9);
    sw.ports[9].cs0 |= ADP_PCIE_CS_0_PE;
    assert(!f.pciDown(3) && f.pciDown(1) == 8);
}

// A nested approved router remains inaccessible through an unapproved
// parent. After both approvals the parent's tunnel is programmed first.
void pciNestedApproval() {
    PciDomain domain;
    auto &d = domain.d;
    domain.addNestedEnclosure();
    assert(domain.refresh());
    auto &f = domain.live();
    assert(f.routerCount == 3);
    assert(domain.connect(f.routers[2].uid) && !f.tunnelCount && d.pciEnables.empty());
    assert(f.connectPci(d, Pcie, d.epoch, [](uint64_t) { return true; }));
    assert(f.tunnelCount == 2 && f.hopCount == 8 && f.tunnels[1].src == 71);
    const std::vector<std::pair<unsigned, bool>> writes = {{3,true},{0,true},{0x303,true},{3,true}};
    assert(d.pciEnables == writes);
}

void addSecondPciDown(FabricDevice &d) {
    d.reg(0, 0, 2, 1) += 1U << 14;
    for (unsigned off : {1U, 2U, 3U, 4U, 5U, 0x10U}) d.reg(0, 9, 1, off) = d.reg(0, 8, 1, off);
    d.reg(0, 9, 1, 3) = 9U << 20;
    d.reg(0, 9, 1, 0x10) &= ~ADP_PCIE_CS_0_PE;
    for (auto &entry : d.config)
        if (std::get<0>(entry.first) == 5 && std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
}

// A dock on the second TRP gets only its mapped DOWN. A complete
// disconnect must preserve the peer's firmware-programmed paths and PE.
void pciKeepsOtherTrp() {
    HotplugDomain domain(true, true, true);
    auto &d = domain.d;
    d.display = true;
    addSecondPciDown(d);
    assert(d.adopt(domain.fabric[0]));
    std::map<Address, uint32_t> boot;
    for (auto &entry : d.config)
        if (std::get<2>(entry.first) == TB_CFG_HOPS && entry.second) boot.insert(entry);
    assert(boot.size() == 4);
    d.reg(0, 5, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    d.event(0, 5, false);
    assert(domain.refresh());
    auto &f = domain.fabric[domain.active];
    assert(f.connectPci(d, Pcie, d.epoch, [](uint64_t) { return true; }));
    assert(f.tunnelCount == 2 && f.tunnels[0].boot && f.tunnels[1].src == 9);
    d.reg(0, 5, 1, 0x11) = 7U << 26;
    d.event(0, 5, true);
    assert(domain.refresh());
    const auto &after = domain.fabric[domain.active];
    assert(after.tunnelCount == 1 && after.tunnels[0].boot && after.hopCount == 4);
    assert((d.reg(0, 8, 1, 0x10) & d.reg(3, 8, 1, 0x10) & ADP_PCIE_CS_0_PE) != 0);
    assert(!(d.reg(0, 9, 1, 0x10) & ADP_PCIE_CS_0_PE));
    for (auto &entry : boot) assert(d.config.at(entry.first) == entry.second);
}

// A fault in the first dock's LTSSM must not strand the second new dock
// behind it on the same enumeration pass.
void pciSecondDockAfterTimeout() {
    HotplugDomain domain(false, true);
    auto &d = domain.d;
    d.display = true;
    addSecondPciDown(d);
    for (auto &entry : d.config)
        if (std::get<2>(entry.first) == TB_CFG_HOPS) entry.second = 0;
    assert(d.adopt(domain.fabric[0]));
    domain.plug();
    d.reg(0, 5, 1, 0x11) = (2U << 26) | (2U << 20) | (4U << 16);
    d.event(0, 5, false);
    assert(domain.refresh());
    auto &f = domain.fabric[domain.active];
    d.reg(3, 8, 1, 0x10) |= 1U << 25;
    assert(!f.connectPci(d, Pcie, d.epoch, [](uint64_t) { return true; }));
    assert(f.tunnelCount == 1 && f.hopCount == 4 && f.tunnels[0].src == 9);
    assert(!(d.reg(0, 8, 1, 0x10) & ADP_PCIE_CS_0_PE));
    assert(d.reg(0, 9, 1, 0x10) & d.reg(5, 8, 1, 0x10) & ADP_PCIE_CS_0_PE);
}

// A DP sink that raises HPD after PCIe activation gets its own IDs.
// Removing just that sink keeps both active PCIe directions.
void pciSharesCreatedDisplay() {
    PciDomain domain;
    auto &d = domain.d;
    assert(domain.refresh() && domain.connect());
    domain.protocols |= Dp;
    d.event(3, 5, false);
    assert(domain.refresh());
    const auto &f = domain.live();
    assert(f.tunnelCount == 2 && f.hopCount == 10 && f.tunnels[0].created && !f.tunnels[0].dp &&
           f.tunnels[1].created && f.tunnels[1].dp && f.tunnels[1].paths == 3);
    d.reg(3, 5, 1, 0x12) = 0;
    d.event(3, 5, true);
    assert(domain.refresh() && domain.live().tunnelCount == 1 && domain.live().hopCount == 4);
    assert(domain.live().tunnels[0].created && d.pciEnables.size() == 2);
}

// A dock carrying both protocols leaves while DP resource deallocation
// is interrupted. Withdraw PCIe before waiting for the DP cleanup retry.
void pciWithdrawsBeforeDisplayRetry() {
    PciDomain domain;
    domain.protocols |= Dp;
    assert(domain.refresh() && domain.connect());
    assert(domain.live().tunnelCount == 2 && domain.live().tunnels[0].dp);
    domain.d.refuseRelease = true;
    domain.unplug();
    assert(!domain.refresh() && !domain.d.refuseRelease);
    assert(domain.d.pciEnables.back() == std::make_pair(0U, false));
    assert(domain.refresh());
    domain.assertEmpty();
}

// Losing an enclosure or its entire dock coincides with a failed DP
// deallocation. Exactly one surviving DOWN must see PE=0 before the retry.
void pciNestedSurpriseRemoval(bool dockGone) {
    PciDomain domain;
    domain.protocols |= Dp;
    auto &d = domain.d;
    domain.addNestedEnclosure();
    assert(domain.refresh());
    assert(domain.live().connectPci(d, domain.protocols, d.epoch, [](uint64_t) { return true; }));
    assert(domain.live().tunnelCount == 3 && domain.live().tunnels[0].dp);
    const auto writes = d.pciEnables.size();
    if (dockGone) {
        domain.unplug();
    } else {
        d.reg(3, 3, 1, 0x11) = 7U << 26;
        d.event(3, 3, true);
        d.reg(3, 5, 1, 0x12) &= ~ADP_DP_CS_2_HPD;
        d.event(3, 5, true);
    }
    d.refuseRelease = true;
    assert(!domain.refresh() && !d.refuseRelease);
    const unsigned parent = dockGone ? 0 : 3;
    assert(d.pciEnables.size() == writes + 1 && d.pciEnables.back() == std::make_pair(parent, false));
    assert(!(d.reg(parent, dockGone ? 8 : 7, 1, 0x10) & ADP_PCIE_CS_0_PE));
    assert(domain.refresh() && d.pciEnables.size() == writes + 1);
    if (dockGone) {
        domain.assertEmpty();
    } else {
        assert(domain.live().tunnelCount == 1 && domain.live().hopCount == 4);
        assert(d.reg(0, 8, 1, 0x10) & d.reg(3, 8, 1, 0x10) & ADP_PCIE_CS_0_PE);
    }
}

// Only first-hop Titan Ridge programs Dn4 then Up0. A bridge timeout
// leaves the working PCIe tunnel active and records the L1 failure.
void pciTitanL1(bool timeout) {
    PciDomain domain;
    assert(domain.refresh());
    auto &f = domain.live();
    auto &sw = f.routers[1];
    sw.device = 0x15ef;
    sw.usb4 = false;
    sw.version = 0;
    sw.plugCap = 0x30;
    domain.d.bridgeTimeout = timeout;
    assert(domain.connect() && f.tunnels[0].l1Failed == timeout);
    const auto &d = domain.d;
    assert(d.bridgeData.size() == (timeout ? 1U : 2U));
    assert(d.bridgeData[0] == 0x0c7806b1 && d.bridgeCommands[0] == 0x40a08143);
    if (!timeout) assert(d.bridgeData[1] == 0x0c5806b1 && d.bridgeCommands[1] == 0x40a00543);
}

// Attach a Ridge enclosure with a v1 serial DROM and no USB4 adapter.
// A secondary-lane notification leaves the tunnel live until the primary
// reports departure, even when its PHY has already lost the cable.
void pciLegacyEnclosure(bool bondable, bool missingLc, bool cl1 = false, bool training = false) {
    PciDomain domain;
    auto &d = domain.d;
    d.legacyRoute = 3;
    d.reg(3, 0, 2, 0) = bondable ? 0x15ef8086 : 0x15788086;
    d.reg(3, 0, 2, 1) |= 0x30;
    d.reg(3, 0, 2, 4) = 0;
    d.reg(3, 0, 2, 0x30) = 0x0d010540;
    auto &events = d.reg(3, 0, 2, 0x31);
    events = 0x17c; // Firmware masked all plug notifications.
    d.reg(3, 0, 2, 0x40) = 0x350; // TMU -> TIME2 -> LC
    d.reg(3, 0, 2, 0x50) = 0x20030500 | (missingLc ? 0 : 0x70);
    d.reg(3, 0, 2, 0x70) = 0x00060500;
    d.reg(3, 0, 2, 0x72) = (0x100 << 16) | (0x10 << 8) | 1;
    d.reg(3, 0, 2, 0x80 + TB_LC_PORT_ATTR) = bondable ? TB_LC_PORT_ATTR_BE : 0;
    auto &sx = d.reg(3, 0, 2, 0x80 + TB_LC_SX_CTRL);
    sx = 0x24;
    auto &td = d.reg(3, 0, 2, 0x50 + TB_TIME_VSEC_3_CS_26);
    td = 0x400;
    d.reg(3, 1, 1, 0x10) = d.reg(0, 3, 1, 0x10) = (2U << 20) | 0x118;
    d.reg(3, 1, 1, 0x18) = 0x300;
    d.reg(0, 3, 1, 0x18) = 0x630;
    d.reg(0, 3, 1, 0x30) = 0x300;
    // The fixture's initial boot inventory predates these host capabilities.
    // Replay the complete discovery path so the CM reads them from the NHI.
    ++domain.badCrc;
    for (unsigned r : {0U, 3U}) {
        for (unsigned i : {0U, 1U})
            d.reg(r, (r ? 1 : 3) + i, 1, 0x11) = (2U << 26) | (1U << 20) | (4U << 16);
    }
    if (training) d.reg(0, 4, 1, 0x11) = 1U << 26;
    if (cl1) {
        // A sibling already consumes this parent's LowRes interval. A Titan
        // with firmware CL1 enabled must join that clock and lift objections.
        d.nhi.ctl.root.first_cap_offset = 0x40;
        d.reg(0, 0, 2, 0x40) = 0x300 | TMU_RTR_CS_0_UCAP;
        d.reg(0, 0, 2, 0x43) = 1000U << 16;
        d.reg(3, 0, 2, 0x40) |= TMU_RTR_CS_0_UCAP;
        d.reg(3, 0, 2, 0x43) = 16U << 16; // The enclosure retained a prior bidirectional rate.
        d.reg(3, 0, 2, 0x59) = 0x30001;
        d.reg(3, 1, 1, 0x11) |= LANE_ADP_CS_1_CL1_ENABLE;
        d.reg(0, 3, 1, 0x11) |= LANE_ADP_CS_1_CL1_ENABLE;
    }
    auto &rom = d.rom[3];
    rom.insert(rom.begin() + 16, 6, 0); // v1 vendor/device/revision before the port entries
    rom[0] = 219 ^ 7;
    rom[8] = 1;
    rom[13] = 1;
    rom[14] = rom.size() - 13;
    auto crc = crc32c(rom.data() + 13, rom.size() - 13);
    memcpy(rom.data() + 9, &crc, 4);
    if (missingLc) {
        assert(!domain.refresh() && d.pciEnables.empty() && sx == 0x24);
        return;
    }
    assert(domain.refresh());
    constexpr uint64_t uid = 1ULL << 56;
    assert(domain.live().routers[1].uid == uid && d.bonded == (bondable && !training));
    assert(events == (0x100U | (bondable ? TB_PLUG_EVENTS_USB_DISABLE : 0)));
    assert(sx == (0x24 | TB_LC_SX_CTRL_UPSTREAM | TB_LC_SX_CTRL_L1C));
    assert((d.reg(0, 3, 1, 0x2b) & PORT_CS_19_PC) && !d.timePosted);
    assert(td == 0x400 && d.reg(3, 0, 2, 0x43) == (cl1 ? 0 : (16U << 16)));
    if (cl1) {
        assert(d.reg(0, 0, 2, 0x43) == 1000U << 16 && d.reg(3, 0, 2, 0x59) == 1);
        assert((d.reg(3, 0, 2, 0x40) & TMU_RTR_CS_0_FREQ_WIND_MASK) == 30U << 16);
        assert(d.reg(3, 1, 1, 0x1b) & d.reg(0, 3, 1, 0x33) & TMU_ADP_CS_3_UDM);
        assert((d.reg(3, 1, 1, 0x1e) & 12) == 12);
    }
    assert(domain.connect() && !domain.live().tunnelCount);
    assert(domain.connect(uid) && domain.live().tunnelCount == 1);
    const auto writes = d.pciEnables.size();
    domain.unplug(4);
    assert(domain.refresh() && domain.live().tunnelCount == 1 && d.pciEnables.size() == writes);
    domain.unplug();
    assert(domain.refresh() && domain.live().routerCount == 1);
    domain.assertEmpty();
}

// A bridge may publish after DLLLA or fail to interrupt. Probe once only
// for stable disagreement; require retirement and a fresh ID on replug.
void pciBridgePublication() {
    PciPublication p {};
    p.change(true, 1, 0);
    assert(!p.observe(0, true, 0x2000, 0) && !p.observe(2000, true, 0x2000, 0));
    assert(!p.observe(2100, true, 0x2000, 99) && !p.probed && !p.pending);
    p.change(false, 2, 3000);
    assert(!p.observe(3000, true, 0, 99));
    assert(!p.observe(5000, true, 0xffff, 99));
    assert(!p.observe(5100, true, 0, 99));
    assert(p.observe(7350, true, 0, 99) && p.claimProbe(0));
    assert(!p.observe(7500, true, 0, 99));
    assert(!p.observe(7600, true, 0, 0) && !p.pending);
    p.change(true, 3, 8000);
    assert(!p.observe(8000, true, 0x2000, 99) && p.pending);
    assert(!p.observe(8250, true, 0x2000, 100) && !p.pending && !p.probed);
}

// IOPCIFamily may still show a boot child after it physically departed.
// Skip an initial boot probe, and reject the stale ID on the next link-up.
void pciBootPublication() {
    PciPublication p {};
    p.seed(true, 99);
    p.change(true, 0, 0);
    assert(!p.pending);
    p.change(false, 0, 100);
    assert(!p.observe(100, true, 0, 99));
    assert(p.observe(2350, true, 0, 99) && p.claimProbe(0));
    p.change(true, 1, 2500);
    assert(!p.observe(2500, true, 0x2000, 99) && p.pending && p.previousChild == 99);
    assert(!p.observe(2750, true, 0x2000, 100) && !p.pending && p.lastChild == 100);
}

// DLLLA can stay asserted during retraining. Catch it both during the
// observation window and between the registry sample and the scan.
void pciBridgeRetraining() {
    PciPublication p {};
    p.change(true, 1, 0);
    assert(!p.observe(0, true, 0x2800, 0));
    assert(!p.observe(2250, true, 0x2800, 0) && !p.stable);
    assert(!p.observe(2500, true, 0x2000, 0));
    assert(p.observe(4750, true, 0x2000, 0) && !p.claimProbe(0x2800) && !p.probed);
    assert(!p.observe(5000, true, 0x2000, 0));
    assert(p.observe(7250, true, 0x2000, 0) && p.claimProbe(0x2000));
    p.change(false, 0, 7500);
    assert(!p.observe(7500, true, 0x0800, 99) && !p.stable);
}

unsigned runPciCases() {
    void (*cases[])() = {pciAdmission, pciInheritedUid, pciLocalBootApproval,
        [] { pciPaths(false); }, [] { pciPaths(true); }, pciLostEnable, pciUnplugOnEnable,
        pciDetectTimeout, pciCreditExhaustion, pciPreservesInheritedAuxCredits, pciEncapsulation,
        pciRetiresAdoptedEncapsulation, pciMappedAdapter, pciNestedApproval, pciKeepsOtherTrp,
        pciSecondDockAfterTimeout, pciSharesCreatedDisplay, pciWithdrawsBeforeDisplayRetry,
        [] { pciTitanL1(false); }, [] { pciTitanL1(true); }, pciBridgePublication, pciBootPublication,
        pciBridgeRetraining, [] { pciNestedSurpriseRemoval(false); }, [] { pciNestedSurpriseRemoval(true); },
        [] { pciLegacyEnclosure(false, false); }, [] { pciLegacyEnclosure(true, false); },
        [] { pciLegacyEnclosure(false, true); }, [] { pciLegacyEnclosure(true, false, true); },
        [] { pciLegacyEnclosure(true, false, false, true); }};
    for (auto run : cases) run();
    return sizeof(cases) / sizeof(cases[0]);
}
